#!/usr/bin/env python3
"""The lab of live and calls (tools/lab/README.md): calls on real sockets, NATs and time, and between versions. Runs inside the labs'
privileged container on pp-cpp-amp's lab machinery (netlab.py, labnode.py — run.sh mounts them); exits non-zero when a
scenario fails.

Each scenario builds a network shape, starts devices (pp-realtime-lab-node: the call stack with no GUI) and a serving node
(the same binary with --serve: their seed and their group calls' relay), and asserts on what the calls show (`state`)
and the frames the engines count. A scenario in VERSIONS runs again with one device from an older build (--old-node),
each way round (CL004)."""

import argparse
import json
import os
import re
import shutil
import signal
import sys
import threading
import time
import traceback

from labnode import LabNode
from netlab import PORT, Scenario, sh

# The engine sends an audio frame every 40 ms (silence included, V067): 25 a second.
FRAMES_PER_SECOND = 25
# The longest wait between two received frames on a steady call (the network's jitter and the receive path's).
STEADY_MAX_GAP_MS = 400
# A call that moves from a relayed link to a direct one: how long until it does, the longest wait between two frames
# meanwhile, and the frames under way or between two reads of the counts.
MOVE_S = 60
MOVE_MAX_GAP_MS = 250
MOVE_SLACK_FRAMES = 5
# A device that moves to another network in a call: how long until media flows both ways again.
NETWORK_MOVE_S = 30
# ... and how long it is on neither network between the two: its call finds both its paths dead, one after the other.
NETWORK_GAP_S = 0.5
# A call back over the relay is on a direct link again within this.
DIRECT_AGAIN_S = 15  # the first punch, 3 s after the call is back, and the move onto its link
DIRECT_AGAIN_OLDER_S = 40  # the second punch: an older peer refuses the first move for 10 s after the reconnect
DIRECT_AGAIN_LAST_S = 100  # the third punch (3, 20 and 60 s apart, and the misses' own time)
OLDER_CALLER_S = 20
LATE_ACCEPT_MS = 300  # C37: past the roster the joiner sends with its accept, and what they say to each other then
# The kinds of path that are direct, as a node's `path_kind` says them.
DIRECT = ("direct", "punched")
# The hearing check's tones (media/HearingMeter.h kHearingToneHz): a current device sends the one at its place in
# `devices`, and says whose it hears (audio-resilience B1).
TONES_HZ = [440, 560, 680, 800, 920, 1040, 1160, 1280]
# I1's budget once a disruption is over (audio-resilience DESIGN § Invariants), and I2's.
RECOVER_S = 3
HONEST_S = 2


class RealtimeNode(LabNode):
    """pp-realtime-lab-node's commands (LabNode.cpp)."""

    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.account = self.ready.get("account", "")
        self.tone = None  # the tone its mic sends (--tone), None for a node without devices (an older build)
        self.suspended = False

    # The OS's events on the device's emulated phone (--phone; audio-resilience B5, LabAudio.cpp).

    def os_event(self, cmd, *args):
        return self.command(cmd, 15, cmd=cmd, args=list(args))

    def audio_state(self):
        return self.command("audio_state", 15, cmd="audio_state")

    def suspend(self):
        """The OS suspends the app: SIGSTOP of the node's process (`ip netns exec` execs it: the pid is the node's).
        It runs nothing until resumed; its sockets age."""
        os.kill(self.proc.pid, signal.SIGSTOP)
        self.suspended = True

    def resume(self):
        os.kill(self.proc.pid, signal.SIGCONT)
        self.suspended = False

    def contact(self, other, ip, by_account=False):
        """This device knows `other`; `by_account`: by the account alone, no device and no address."""
        return self.command("contact", 15, cmd="contact", account=other.account, peer=other.peer_id,
                            multiaddr=Scenario.addr(other, ip), by_account=by_account)

    def group(self, group_id, members, epoch=None):
        """The group's chat; `epoch`: this device's copy of its list (newer the higher; an older node ignores it)."""
        fields = {"group_id": group_id, "members": [m.account for m in members]}
        if epoch is not None:
            fields["epoch"] = epoch
        return self.command("group", 15, cmd="group", **fields)

    def call(self, *people, group_id=None):
        fields = {"cmd": "call", "to": [p.account for p in people]}
        if group_id:
            fields["group_id"] = group_id
        return self.command("call", 20, **fields)

    def send(self, **fields):
        """A command without waiting for its answer (wait for it with `wait`)."""
        self.proc.stdin.write(json.dumps(fields) + "\n")
        self.proc.stdin.flush()

    def accept(self):
        return self.command("accept", 15, cmd="accept")

    def decline(self):
        return self.command("decline", 15, cmd="decline")

    def leave(self):
        return self.command("leave", 15, cmd="leave")

    def watch(self):
        return self.command("watch", 15, cmd="watch")

    def network(self, cellular=False):
        """The device's network moved, onto mobile data when `cellular` (an older node knows no difference)."""
        return self.command("network", 15, cmd="network", cellular=cellular)

    def serve_circuits(self, on):
        """A serving node takes new circuits, or refuses them (those it carries go on)."""
        return self.command("serve_circuits", 15, cmd="serve_circuits", on=on)

    def late_accepts(self, ms):
        """A CallAccept reaches this device `ms` late: what was sent after it goes first."""
        return self.command("late_accepts", 15, cmd="late_accepts", ms=ms)

    def state(self):
        return self.command("state", 20, cmd="state")

    # --- The live mode (--live: a product without calls, live-products LP002) ---

    def live(self, session, relay, members, timeout=30, note=""):
        """The session on `relay` (a seed's address), the other `members` admitted with their keys (none: this device
        asks to join, with `note`); once seated."""
        return self.command("live", timeout, cmd="live", session=session, relay=relay, note=note,
                            members=[{"id": m.account, "identity_key": m.ready.get("identity_key", "")}
                                     for m in members])

    def admit(self, who):
        return self.command("admit", 15, cmd="admit", id=who.account)

    def refuse(self, who, reason):
        return self.command("refuse", 15, cmd="refuse", id=who.account, reason=reason)

    def send_text(self, text):
        return self.command("send", 15, cmd="send", text=text)

    def signal(self, kind, *to):
        return self.command("signal", 15, cmd="signal", kind=kind, to=[m.account for m in to])

    def forge(self):
        return self.command("forge", 15, cmd="forge")

    def replay(self):
        return self.command("replay", 15, cmd="replay")

    def kill(self):
        """The device dies: no leave, no bye."""
        self.proc.kill()
        self.proc.wait()
        try:
            self.proc.stdin.close()
        except (BrokenPipeError, OSError):
            pass

    def quit(self, timeout=20):
        if self.proc.poll() is not None:  # killed by the scenario
            return self.proc.returncode
        if self.suspended:
            self.resume()
        return super().quit(timeout)


# --- Waiting on what the calls show ---------------------------------------------------------------------------------


def until(nodes, ok, timeout, step=0.25):
    """Poll each node's state until `ok(states)` holds (states: name → state) or `timeout`; the last states."""
    end = time.monotonic() + timeout
    while True:
        states = {node.name: node.state() for node in nodes}
        if ok(states) or time.monotonic() > end:
            return states
        time.sleep(step)


def in_call(state):
    return state.get("phase") == "InCall" and state.get("media_status") == "Live"


def watch(state):
    return state.get("media", {}).get("watch", {})


def call_row(state, call_id):
    for row in state.get("calls", []):
        if row.get("call_id") == call_id:
            return row
    return {}


def publishers(state):
    """Publisher streams the engine has received from (since its start)."""
    return [x for x in state.get("media", {}).get("streams", []) if x.get("rx", 0) > 0]


def stream_rx(state):
    """Frames received per publisher stream since the watch."""
    return {s["stream"]: s["rx"] for s in watch(state).get("streams", [])}


def expect_media(s, name, state, seconds, publishers=1, max_gap_ms=STEADY_MAX_GAP_MS):
    """`name` received from `publishers` streams for the last `seconds` (most frames, no long gap)."""
    w = watch(state)
    least = int(seconds * FRAMES_PER_SECOND * 0.8) * publishers
    s.expect(f"{name}: frames arrive", w.get("rx", 0) >= least, w)
    heard = [rx for rx in stream_rx(state).values() if rx >= seconds * FRAMES_PER_SECOND * 0.6]
    s.expect(f"{name}: from {publishers} publisher(s)", len(heard) >= publishers, w)
    s.expect(f"{name}: no gap past {max_gap_ms} ms", 0 < w.get("max_gap_ms", -1) <= max_gap_ms, w)
    s.expect(f"{name}: frames go out", w.get("tx", 0) >= int(seconds * FRAMES_PER_SECOND * 0.8), w)


# --- Shapes -----------------------------------------------------------------------------------------------------------


def devices(s, names, seeds, phone=None, rules=None, without=None, own=(), cold=(), nobody=()):
    """Start a device in each namespace of `names`, its seeds `seeds`, all on this scenario's inbox. A current device
    sends the tone at its place (--tone) and says whose it hears; `phone` ("ios", "android") gives each current device
    an emulated phone (--phone), under `rules` (the iPhone's variants, --rules). An older build takes none of these.
    `without`: a device's name to the nodes it does not know. `own`: serving nodes each device's person owns
    (--own-node: one node's addresses with commas between); an older build has no such list, so there the node is a seed,
    at its last address. `cold`: devices that do not park at it at their start. `nobody`: devices whose Direct connections
    audience is Nobody (--audience); an older build has Everyone."""
    inbox = os.path.join(s.out, f"{s.name}-inbox")
    shutil.rmtree(inbox, ignore_errors=True)
    os.makedirs(inbox)
    nodes = []
    for i, name in enumerate(names):
        args = ["--inbox", inbox]
        for seed in seeds:
            if seed not in (without or {}).get(name, ()):
                args += ["--seed", seed]
        for node in own:
            if node not in (without or {}).get(name, ()):
                args += ["--seed", node.split(",")[-1]] if s.versions.get(name) == "old" else ["--own-node", node]
        if name in cold and s.versions.get(name) != "old":
            args += ["--own-nodes-cold"]
        if name in nobody and s.versions.get(name) != "old":
            args += ["--audience", "nobody"]
        audio = []
        if s.versions.get(name) != "old":
            audio = ["--tone", str(i % len(TONES_HZ))]
            if phone:
                audio += ["--phone", phone]
            if rules:
                audio += ["--rules", rules]
        node = s.node(name, name, *args, *audio)
        node.tone = TONES_HZ[i % len(TONES_HZ)] if audio else None
        nodes.append(node)
    return nodes


def live_devices(s, names, seeds):
    """Start the live product (--live) in each namespace of `names`, its seeds `seeds`."""
    args = ["--live"]
    for seed in seeds:
        args += ["--seed", seed]
    return [s.node(name, name, *args) for name in names]


def live_session(s, nodes, relay, session="game:table-1"):
    """Each of `nodes` starts the session on `relay`, the others admitted with their keys (as a link names them)."""
    for node in nodes:
        r = node.live(session, relay, [m for m in nodes if m is not node])
        s.expect(f"{node.name}: seated", r.get("ok"), r)


def got(state, field, sender, what):
    """How many of `state`'s signals (kind) or data (text) came from `sender` and read `what`."""
    key = "kind" if field == "signals" else "text"
    return len([x for x in state.get(field, []) if x.get("from") == sender.account and x.get(key) == what])


def asked(state, sender):
    """The notes `sender` asked to be admitted with, in `state`."""
    return [x.get("note") for x in state.get("asked", []) if x.get("from") == sender.account]


def introduce(pairs):
    """Each device knows the other: (node, ip it advertises) for each."""
    for one, one_ip in pairs:
        for other, other_ip in pairs:
            if one is not other:
                r = one.contact(other, other_ip)
                if not r.get("ok"):
                    raise RuntimeError(f"{one.name} contact {other.name}: {r}")


def lan(s, hosts, relays=1):
    """`hosts` on one LAN behind a cone router; `relays` serving nodes outside (11.0.0.10, .20, …). The relays' seeds."""
    n = s.net
    n.bridge("inet0")
    n.bridge("lan1")
    seeds = []
    for i in range(relays):
        name = f"relay{i + 1}"
        ip = f"11.0.0.{10 * (i + 1)}"
        n.host(name, "inet0", f"{ip}/24")
        relay = s.node(name, name, "--serve")
        seeds.append(s.addr(relay, ip))
    n.router("r1", "inet0", "11.0.0.2/24", "lan1", "10.1.0.1/24", "cone")
    ips = {}
    for i, host in enumerate(hosts):
        ips[host] = f"10.1.0.{i + 2}"
        n.host(host, "lan1", f"{ips[host]}/24", "10.1.0.1")
    return seeds, ips


def behind_nats(s, hosts, nat, routed=False, relays=1):
    """Each of `hosts` behind its own NAT router (`nat`: cone or symmetric); relays outside. Flat internet on inet0, or
    `routed` (two core routers between two edges, 20 ms per access link)."""
    n = s.net
    seeds = []
    if routed:
        n.routed_internet()
        for i in range(relays):
            name = f"relay{i + 1}"
            ip = f"11.0.0.{10 * (i + 1)}"
            n.host(name, "mid", f"{ip}/24")
            n.service_routes(name)
            seeds.append(s.addr(s.node(name, name, "--serve"), ip))
    else:
        n.bridge("inet0")
        for i in range(relays):
            name = f"relay{i + 1}"
            ip = f"11.0.0.{10 * (i + 1)}"
            n.host(name, "inet0", f"{ip}/24")
            seeds.append(s.addr(s.node(name, name, "--serve"), ip))
    ips = {}
    for i, host in enumerate(hosts):
        lan_bridge = f"lan{i + 1}"
        router = f"r{i + 1}"
        n.bridge(lan_bridge)
        if routed:
            edge = ("edgea", "11.0.1") if i % 2 == 0 else ("edgeb", "11.0.2")
            n.router(router, edge[0], f"{edge[1]}.{i + 2}/24", lan_bridge, f"10.{i + 1}.0.1/24", nat,
                     wan_gateway=f"{edge[1]}.1")
            n.netem(router, "wan", "delay 20ms")
        else:
            n.router(router, "inet0", f"11.0.0.{100 + i}/24", lan_bridge, f"10.{i + 1}.0.1/24", nat)
        ips[host] = f"10.{i + 1}.0.2"
        n.host(host, lan_bridge, f"{ips[host]}/24", f"10.{i + 1}.0.1")
    return seeds, ips


def cut(ns):
    """`ns` loses its network: every UDP datagram in and out dropped (undo: mend)."""
    sh(f"ip netns exec {ns} nft add table inet labcut")
    sh(f"ip netns exec {ns} nft 'add chain inet labcut in {{ type filter hook input priority 0; }}'")
    sh(f"ip netns exec {ns} nft 'add chain inet labcut out {{ type filter hook output priority 0; }}'")
    sh(f"ip netns exec {ns} nft add rule inet labcut in meta l4proto udp drop")
    sh(f"ip netns exec {ns} nft add rule inet labcut out meta l4proto udp drop")


def mend(ns):
    sh(f"ip netns exec {ns} nft delete table inet labcut")


def drop_udp_from(ns, ip):
    """In `ns`, drop every UDP datagram from `ip` (undo: allow_udp)."""
    sh(f"ip netns exec {ns} nft add table inet labdrop")
    sh(f"ip netns exec {ns} nft 'add chain inet labdrop in {{ type filter hook input priority 0; }}'")
    sh(f"ip netns exec {ns} nft add rule inet labdrop in ip saddr {ip} meta l4proto udp drop")


def allow_udp(ns):
    sh(f"ip netns exec {ns} nft delete table inet labdrop")


def place_and_answer(s, caller, callee, timeout=45):
    """`caller` calls `callee`, who answers once it rings; both in the call with media live. The call id."""
    placed = caller.call(callee)
    s.expect("the call is placed", placed.get("ok"), placed)
    rang = until([callee], lambda st: st[callee.name].get("ringing"), 20)
    s.expect(f"{callee.name} rings", rang[callee.name].get("ringing") == placed.get("call_id"), rang[callee.name])
    callee.accept()
    states = until([caller, callee], lambda st: all(in_call(x) for x in st.values()), timeout)
    for name, state in states.items():
        s.expect(f"{name}: in the call, media live", in_call(state), state)
    return placed.get("call_id"), states


def heard_tones(state):
    """The tones this device's hearing check hears now, one per stream (an older build says none)."""
    return {x["heard"]["tone"] for x in state.get("media", {}).get("streams", []) if x.get("heard", {}).get("tone")}


def hears(node, others, state):
    """`node`, by its `state`, hears the tone of each of `others` that sends one (True when it has no hearing check)."""
    if node.tone is None:
        return True
    want = {o.tone for o in others if o.tone is not None}
    return want <= heard_tones(state)


def expect_heard(s, nodes, within=0):
    """The hearing check (B1): each current device hears the tone of every other current one (within `within` s). The
    counters alone pass a call nobody hears (V067: silence is sent too), so this is checked beside them."""
    end = time.monotonic() + within
    for node in nodes:
        others = [o for o in nodes if o is not node]
        state = node.state()  # one answer decides, and is the one reported: the next may say another thing
        while not hears(node, others, state) and time.monotonic() < end:
            time.sleep(0.25)
            state = node.state()
        s.expect(f"{node.name}: hears the others", hears(node, others, state),
                 {"heard": sorted(heard_tones(state)), "media": state.get("media", {})})


def steady(s, nodes, seconds=5, publishers=1):
    """Media flows steadily at each of `nodes` for `seconds`, and each hears the others."""
    for node in nodes:
        node.watch()
    time.sleep(seconds)
    for node in nodes:
        expect_media(s, node.name, node.state(), seconds, publishers)
    expect_heard(s, nodes)


def hang_up(s, leaver, other, call_id):
    leaver.leave()
    states = until([leaver, other], lambda st: all(x.get("phase") == "Idle" for x in st.values()), 20)
    for name, state in states.items():
        s.expect(f"{name}: idle after the hang-up", state.get("phase") == "Idle", state)
    s.expect(f"{leaver.name} left", call_row(states[leaver.name], call_id).get("end_reason") == "LocalLeave",
             states[leaver.name])
    s.expect(f"{other.name}: ended by them", call_row(states[other.name], call_id).get("end_reason") == "RemoteEnded",
             states[other.name])


# --- Scenarios --------------------------------------------------------------------------------------------------------


def lan_call(s):
    """C1 — two devices on one LAN behind a router; a serving node outside. A 1:1 call placed and answered: both in
    the call, media both ways with no gap, the hang-up ends it on both sides."""
    seeds, ips = lan(s, ["a", "b"])
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, states = place_and_answer(s, a, b)
    s.results["path_kind"] = {n: st.get("path_kind") for n, st in states.items()}
    steady(s, [a, b])
    hang_up(s, a, b, call_id)


def relayed_call(s):
    """C2 — each device behind its own symmetric NAT (no punch can work); a serving node outside. The call connects
    over the relay and media flows both ways."""
    seeds, ips = behind_nats(s, ["a", "b"], "symmetric")
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, states = place_and_answer(s, a, b, timeout=60)
    s.results["path_kind"] = {n: st.get("path_kind") for n, st in states.items()}
    steady(s, [a, b])
    hang_up(s, b, a, call_id)


def punched_call(s):
    """C3 — each device behind its own cone NAT, two core routers between, 20 ms per access link; a serving node in
    the middle. The call connects (relayed or punched) and media flows; within 20 s it is on a direct link (the
    upgrade punches through the cone NATs), with no gap past 1 s while it moves."""
    seeds, ips = behind_nats(s, ["a", "b"], "cone", routed=True)
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, states = place_and_answer(s, a, b, timeout=60)
    s.results["first_path_kind"] = {n: st.get("path_kind") for n, st in states.items()}
    for node in (a, b):
        node.watch()
    moved = until([a, b], lambda st: all(x.get("path_kind") in DIRECT for x in st.values()), 20, step=0.5)
    s.results["path_kind"] = {n: st.get("path_kind") for n, st in moved.items()}
    s.expect("the call moves onto a direct link", all(x.get("path_kind") in DIRECT for x in moved.values()),
             s.results["path_kind"])
    time.sleep(3)
    for node in (a, b):
        st = node.state()
        s.expect(f"{node.name}: in the call", in_call(st), st)
        s.expect(f"{node.name}: no gap past 1000 ms over the move", 0 < watch(st).get("max_gap_ms", -1) <= 1000,
                 watch(st))
    hang_up(s, a, b, call_id)


def pair_goes_live(s, pair, timeout):
    """From now, the answer: both of `pair` in the call with media; `<name>_live_after_s` says how soon each was."""
    answered = time.monotonic()
    live = {}

    def both_live(states):
        for name, state in states.items():
            if in_call(state):
                live.setdefault(name, round(time.monotonic() - answered, 2))
        return len(live) == 2

    states = until(pair, both_live, timeout, step=0.02)
    s.expect("both in the call, media live", len(live) == 2, states)
    s.results.update({f"{name}_live_after_s": after for name, after in live.items()})


def call_by_account_alone(s):
    """C60 — C3's shape, and the caller knows the callee by their account alone: no device, no address, nothing learned
    yet (a device that was restarted). The accept says where the callee is; the call connects and media flows."""
    seeds, ips = behind_nats(s, ["a", "b"], "cone", routed=True)
    a, b = devices(s, ["a", "b"], seeds)
    for one, other, by_account in ((a, b, True), (b, a, False)):
        known = one.contact(other, ips[other.name], by_account=by_account)
        s.expect(f"{one.name} knows {other.name}", known.get("ok"), known)
    placed = a.call(b)
    s.expect("the call is placed", placed.get("ok"), placed)
    rang = until([b], lambda st: st["b"].get("ringing"), 20, step=0.05)
    s.expect("b rings", rang["b"].get("ringing") == placed.get("call_id"), rang["b"])
    b.accept()
    pair_goes_live(s, [a, b], 60)
    steady(s, [a, b])
    hang_up(s, a, b, placed.get("call_id"))


def one_gone_while_connecting(s, how, who="a"):
    """A 1:1 call over two home NATs; `who` (a: the caller, b: the callee) goes once the other's media leg is under way
    and before media flows: a hang-up (C64), a hang-up the other is not told of (C65, and C69 the callee's), a device
    that dies (C66). The other's call ends too; `idle_after_s` says how long after."""
    seeds, ips = behind_nats(s, ["a", "b"], "cone", routed=True)
    for router in ("r1", "r2"):  # a slow way: the connect takes long enough to go in
        s.net.netem(router, "lan", "delay 80ms")
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    goes, stays = (a, b) if who == "a" else (b, a)
    placed = a.call(b)
    s.expect("the call is placed", placed.get("ok"), placed)
    rang = until([b], lambda st: st["b"].get("ringing"), 20, step=0.05)
    s.expect("b rings", rang["b"].get("ringing") == placed.get("call_id"), rang["b"])
    log = os.path.join(s.out, f"{s.name}-{stays.name}.log")
    before = os.path.getsize(log)
    b.accept()
    end = time.monotonic() + 30
    while time.monotonic() < end and not grew_with(log, before, "CallMediaLeg"):
        time.sleep(0.002)
    gone = time.monotonic()
    if how == "dies":
        goes.kill()
    else:
        if how == "unheard":  # what who goes sends the other from here is written nowhere
            inbox = os.path.join(s.out, f"{s.name}-inbox", "inbox-" + stays.account.replace(":", "_"))
            os.rename(inbox, inbox + ".closed")
            with open(inbox, "w", encoding="utf-8"):
                pass
        goes.leave()
    ended = until([stays], lambda st: st[stays.name].get("phase") == "Idle", 120, step=0.1)[stays.name]
    s.results["idle_after_s"] = round(time.monotonic() - gone, 1)
    s.results["media_had_come"] = grew_with(log, before, "CallMediaLeg media ready")
    s.expect(f"{stays.name}: the call ended", ended.get("phase") == "Idle", ended)
    s.results["end_reason"] = call_row(ended, placed.get("call_id")).get("end_reason")


def grew_with(path, since, text):
    """`path` has `text` in what was written past its first `since` bytes."""
    with open(path, "rb") as log:
        log.seek(since)
        return text.encode() in log.read()


def relayed_call_goes_direct(s):
    """C21 — C3's shape, each device dropping what comes from the other's NAT, so the call can only start relayed. With
    media flowing the drops go, and the call moves onto a direct link make-before-break: the old path carries media
    until the new one does. Expect both on a direct link, no gap past MOVE_MAX_GAP_MS over the move, and as many frames
    received as the other sent (within MOVE_SLACK_FRAMES, what is under way when the counts are read)."""
    seeds, ips = behind_nats(s, ["a", "b"], "cone", routed=True)
    drop_udp_from("a", "11.0.2.3")  # b's NAT
    drop_udp_from("b", "11.0.1.2")  # a's
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, _ = place_and_answer(s, a, b, timeout=60)
    steady(s, [a, b], seconds=10)  # long enough for the upgrade's punches, which must fail
    first = {n.name: n.state().get("path_kind") for n in (a, b)}
    s.expect("the call stays relayed while they are dropped", set(first.values()) == {"circuit"}, first)
    for node in (a, b):
        node.watch()
    allow_udp("a")
    allow_udp("b")
    opened = time.monotonic()
    moved = until([a, b], lambda st: all(x.get("path_kind") in DIRECT for x in st.values()), MOVE_S, step=0.5)
    s.results["moved_after_s"] = round(time.monotonic() - opened, 1)
    s.results["path_kind"] = {n: st.get("path_kind") for n, st in moved.items()}
    s.expect("the call moves onto a direct link", all(x.get("path_kind") in DIRECT for x in moved.values()),
             s.results["path_kind"])
    time.sleep(3)  # media on the new path a while
    end = {n.name: n.state() for n in (a, b)}
    for name, other in (("a", "b"), ("b", "a")):
        got, sent = watch(end[name]), watch(end[other])
        s.results[f"{name}_over_the_move"] = {"rx": got.get("rx"), "sent": sent.get("tx"),
                                              "max_gap_ms": got.get("max_gap_ms")}
        s.expect(f"{name}: in the call", in_call(end[name]), end[name])
        s.expect(f"{name}: no gap past {MOVE_MAX_GAP_MS} ms over the move",
                 0 < got.get("max_gap_ms", -1) <= MOVE_MAX_GAP_MS, got)
        s.expect(f"{name}: no frame lost to the move", got.get("rx", 0) >= sent.get("tx", 0) - MOVE_SLACK_FRAMES,
                 {"got": got, "sent": sent})
    expect_heard(s, [a, b])
    hang_up(s, a, b, call_id)


def link_lost_and_mended(s):
    """C4 — a 1:1 call on a LAN; one device loses its network for 8 s. Both show the call reconnecting (the path
    Recovering: the link lost; the peer is not dimmed meanwhile, our side's recovery says so), then the link comes back:
    the call goes on, media flows again, nothing ended."""
    seeds, ips = lan(s, ["a", "b"])
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, _ = place_and_answer(s, a, b)
    steady(s, [a, b], seconds=3)
    cut("a")
    lost = until([a, b], lambda st: all(x.get("media_status") == "Reconnecting" for x in st.values()), 12)
    for name, state in lost.items():
        s.expect(f"{name}: reconnecting while the link is gone", state.get("media_status") == "Reconnecting", state)
    time.sleep(max(0, 8 - 4))
    mend("a")
    back = until([a, b], lambda st: all(in_call(x) for x in st.values()), 30)
    for name, state in back.items():
        s.expect(f"{name}: back in the call", in_call(state), state)
        s.expect(f"{name}: the call did not end", call_row(state, call_id).get("state") == "Joined", state)
    steady(s, [a, b], seconds=4)
    hang_up(s, b, a, call_id)


def counts_from(s, name):
    """The path number `name`'s end counted the next path from when both its paths went: that of the path it was on before
    the call's last switch, or is still on when there was none since. From its log (an older build says it too)."""
    numbers = [0]
    switched = False
    with open(os.path.join(s.out, f"{s.name}-{name}.log"), errors="replace") as log:
        for line in log:
            if "[LivePaths]" not in line:
                continue
            on = re.search(r"(?:switched|failover|back onto the path it left) .*path_gen=(\d+)", line)
            if on:
                numbers.append(int(on.group(1)))
                switched = "switched" in line
    return numbers[-2] if switched else numbers[-1]


def drop_unasked(router):
    """`router` drops UDP from outside that answers nothing sent from inside, and keeps no memory of it: as a home
    router's firewall does. Without it, Linux delivers the datagram to the router itself and remembers it."""
    sh(f"ip netns exec {router} nft add table ip labwall")
    sh(f"ip netns exec {router} nft 'add chain ip labwall in {{ type filter hook input priority 0; }}'")
    sh(f"ip netns exec {router} nft add rule ip labwall in iifname wan meta l4proto udp drop")


def another_network(s):
    """A third edge of the routed internet (11.0.3.0/24), with a cone NAT r3 on it and the bridge `mobile` behind: the
    network a device moves to. Four hops from the other NATs, as they are from each other: a punch's primers (TTL 2 and
    3) must die on the way, for a NAT that sees one before its own side has sent maps that side to another port."""
    n = s.net
    for bridge in ("edgec", "mobile"):
        n.bridge(bridge)
    n.core("core3", [("edgec", "11.0.3.1/24"), ("mid", "11.0.0.3/24")],
           [("11.0.1.0/24", "11.0.0.1"), ("11.0.2.0/24", "11.0.0.2")])
    for ns in ("core1", "core2", "relay1"):
        sh(f"ip -n {ns} route add 11.0.3.0/24 via 11.0.0.3")
    n.router("r3", "edgec", "11.0.3.2/24", "mobile", "10.9.0.1/24", "cone", wan_gateway="11.0.3.1")
    n.netem("r3", "wan", "delay 20ms")


def network_moved(s, mover_calls=True, firewall=False, then_hang_up=True, cellular=False):
    """C22 — a 1:1 call between two devices, each behind its own cone NAT (C3's network), on a direct link with the relay
    behind it; one leaves its network for another, as a phone that goes from Wi-Fi to mobile: its interface goes down, a
    moment later another comes up with another address behind another NAT, and the app says that the network changed.
    Both of the call's paths go, and the two ends lose them in another order: one on the relay last, the other on the
    direct link, so they count the next path from different numbers (checked: else the run says nothing of that case).
    The call goes on: media both ways within NETWORK_MOVE_S, each hears the other, the same call; and the
    device advertises its new address, not the old."""
    seeds, ips = behind_nats(s, ["a", "b"], "cone", routed=True)
    another_network(s)
    if firewall:
        for router in ("r1", "r2", "r3"):
            drop_unasked(router)
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    caller, called = (a, b) if mover_calls else (b, a)
    call_id, _ = place_and_answer(s, caller, called, timeout=60)
    first = until([a, b], lambda st: all(x.get("path_kind") in DIRECT for x in st.values()), MOVE_S, step=0.5)
    s.expect("the call is on a direct link", all(x.get("path_kind") in DIRECT for x in first.values()),
             {n: st.get("path_kind") for n, st in first.items()})
    steady(s, [a, b], seconds=5)  # past the move onto it: the relay is the standby
    sh("ip -n a link set eth0 down")
    time.sleep(NETWORK_GAP_S)
    s.net.attach("a", "mobile0", "mobile", "10.9.0.2/24", "10.9.0.1")
    a.network(cellular)
    moved = time.monotonic()
    for node in (a, b):
        node.watch()

    def flows(states):
        return bool(states) and all(
            in_call(x) and watch(x).get("rx", 0) >= FRAMES_PER_SECOND for x in states.values())

    def listens(states):
        parts = [part for address in states.get("a", {}).get("listen", []) for part in address.split("/")]
        return "10.9.0.2" in parts and ips["a"] not in parts

    says_listen = s.versions.get("a") != "old"  # an older node's state has no `listen`
    listen_after = None
    states = {}
    while time.monotonic() - moved < NETWORK_MOVE_S and not (
            flows(states) and (listen_after is not None or not says_listen)):
        states = until([a, b], flows, 0)
        if listen_after is None and listens(states):
            listen_after = round(time.monotonic() - moved, 1)
        if flows(states) and "back_after_s" not in s.results:
            s.results["back_after_s"] = round(time.monotonic() - moved, 1)
        time.sleep(0.1)
    s.results["advertises_new_after_s"] = listen_after
    s.results["path_kind"] = {n: st.get("path_kind") for n, st in states.items()}
    counted = {n.name: counts_from(s, n.name) for n in (a, b)}
    s.results["counts_from"] = counted
    s.expect("the ends count the next path from different numbers (the case this scenario is for)",
             counted["a"] != counted["b"], counted)
    if says_listen:
        s.expect("the device that moved advertises its new address alone", listen_after is not None,
                 states.get("a", {}).get("listen"))
    for name, state in states.items():
        s.expect(f"{name}: media flows again within {NETWORK_MOVE_S} s", in_call(state) and
                 watch(state).get("rx", 0) >= FRAMES_PER_SECOND, state)
        s.expect(f"{name}: the same call", call_row(state, call_id).get("state") == "Joined", state)
    if then_hang_up:
        steady(s, [a, b], seconds=4)
        hang_up(s, b, a, call_id)
    return a, b, call_id


def network_moved_at_the_called(s):
    """C24 — C22, but the device that moves was called. It reaches the caller again after its network change; the caller
    learns of the loss from the silence alone."""
    network_moved(s, mover_calls=False)


def direct_again(s, within_s, firewall=True, mover_calls=True, may_stay=False):
    """C22 or C24, and then the call that came back over the relay moves onto a direct link again within `within_s`,
    make-before-break: no gap past 1 s. An older build at the end that stayed changes nothing: the one that came back
    releases the path that end left (K017). A caller of an older build that moves makes no new try: its call may stay on
    the relay, and lasts. So may one of this build where its tries may all miss (`may_stay`)."""
    a, b, call_id = network_moved(s, mover_calls, firewall, then_hang_up=False)
    caller = "a" if mover_calls else "b"
    for node in (a, b):
        node.watch()
    began = time.monotonic()
    if s.versions.get("a") == "old" and caller == "a":
        within_s = OLDER_CALLER_S
        may_stay = True
    elif s.versions.get("a") == "old":
        within_s = max(within_s, DIRECT_AGAIN_OLDER_S)
    states = until([a, b], lambda st: all(x.get("path_kind") in DIRECT for x in st.values()), within_s, step=0.2)
    direct = all(state.get("path_kind") in DIRECT for state in states.values())
    s.results["direct_after_s"] = round(time.monotonic() - began, 1) if direct else None
    s.results["tries"] = tries_for_direct(s, caller)
    s.expect(f"on a direct link within {within_s} s", direct or may_stay, states)
    s.expect("three tries at most", s.results["tries"]["tries"] <= 3, s.results["tries"])
    for name, state in states.items():
        s.expect(f"{name}: no gap past 1000 ms", 0 < watch(state).get("max_gap_ms", -1) <= 1000, watch(state))
    steady(s, [a, b], seconds=5)
    hang_up(s, b, a, call_id)


def network_moved_to_mobile_data(s):
    """C23 — C22, the other network being mobile data: the pair's policy changes with it (the relay anchors the call)."""
    network_moved(s, cellular=True)


def reconnect_counts(s, name, since):
    """What `name`'s log says of its reconnect after its last `since` line: the bridges it asked relays for."""
    with open(os.path.join(s.out, f"{s.name}-{name}.log"), errors="replace") as log:
        lines = log.read().splitlines()
    starts = [i for i, line in enumerate(lines) if since in line]
    tail = lines[starts[-1]:] if starts else []
    end = next((i for i, line in enumerate(tail) if " gone set=" in line), len(tail))
    return {"reaches": sum("reach reanchor" in line for line in tail[:end]),
            "bridges_asked": sum("EnsureViaCircuit try" in line for line in tail[:end])}


def peer_gone_behind_nats(s):
    """C27 — C22's call, but the other device loses its network for good: the caller reconnects for the whole window and
    then the call ends. What that costs a relay: the bridges the caller asked for in the window (`results`)."""
    seeds, ips = behind_nats(s, ["a", "b"], "cone", routed=True)
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, _ = place_and_answer(s, a, b, timeout=60)
    first = until([a, b], lambda st: all(x.get("path_kind") in DIRECT for x in st.values()), MOVE_S, step=0.5)
    s.expect("the call is on a direct link", all(x.get("path_kind") in DIRECT for x in first.values()), first)
    steady(s, [a, b], seconds=5)
    cut("b")
    ended = until([a], lambda st: call_row(st["a"], call_id).get("state") == "Ended", 60, step=0.5)
    s.expect("a: the call ended", call_row(ended["a"], call_id).get("state") == "Ended", ended["a"])
    s.results["window"] = reconnect_counts(s, "a", "reconnecting (window")
    mend("b")


def network_moved_to_a_public_peer(s, direct_after=0, relay_refuses=False, cellular=False):
    """C28 — C22, but the other device has a public address, so the direct dial of the reconnect lands. `direct_after`
    (C29, 4 s): the direct way opens only that long after the change, so the relay lands first, and the call then
    moves onto the direct link with the relay behind it. `relay_refuses` (C33): the relay takes no circuit any more.
    `cellular` (C34): the other network is mobile data."""
    seeds, ips = behind_nats(s, ["a"], "cone", routed=True)
    s.net.host("b", "mid", "11.0.0.50/24")
    s.net.service_routes("b")
    another_network(s)
    sh("ip -n b route add 11.0.3.0/24 via 11.0.0.3")
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, "11.0.0.50")])
    call_id, _ = place_and_answer(s, a, b, timeout=60)
    first = until([a, b], lambda st: all(x.get("path_kind") in DIRECT for x in st.values()), MOVE_S, step=0.5)
    s.expect("the call is on a direct link", all(x.get("path_kind") in DIRECT for x in first.values()), first)
    steady(s, [a, b], seconds=7)  # past the standby's first wait (K003: 5 s)
    if direct_after:
        drop_udp_from("b", "11.0.3.2")
    if relay_refuses:
        refuses = next(n for n in s.nodes if n.name == "relay1").serve_circuits(False)
        s.expect("the relay refuses circuits", refuses.get("ok"), refuses)
    sh("ip -n a link set eth0 down")
    time.sleep(NETWORK_GAP_S)
    s.net.attach("a", "mobile0", "mobile", "10.9.0.2/24", "10.9.0.1")
    a.network(cellular)
    moved = time.monotonic()
    for node in (a, b):
        node.watch()
    opened = False
    seen = []
    states = {}
    while time.monotonic() - moved < NETWORK_MOVE_S:
        now = round(time.monotonic() - moved, 1)
        if direct_after and not opened and now >= direct_after:
            allow_udp("b")
            opened = True
        states = {n.name: n.state() for n in (a, b)}
        if all(watch(x).get("rx", 0) >= FRAMES_PER_SECOND for x in states.values()):
            s.results.setdefault("back_after_s", now)
        kind = states["a"].get("path_kind") if "back_after_s" in s.results else None
        if kind and (not seen or seen[-1][1] != kind):
            seen.append((now, kind))
        if "back_after_s" in s.results and kind in DIRECT and now > s.results["back_after_s"] + 8:
            break  # past the standby's wait again
        time.sleep(0.1)
    s.results["path_kinds"] = seen
    s.results["reconnect"] = reconnect_counts(s, "a", "reconnecting (window")
    s.expect("the call is back", "back_after_s" in s.results, states)
    s.expect("on a direct link in the end", states["a"].get("path_kind") in DIRECT, seen)
    steady(s, [a, b], seconds=4)
    hang_up(s, b, a, call_id)


def direct_link_opens_late(s):
    """C29 — C28, the direct way opening 4 s after the change."""
    network_moved_to_a_public_peer(s, direct_after=4)


def direct_link_opens_last(s):
    """C36 — C33, the direct way opening only 20 s after the change: the dials go on to the end of the window (30 s)."""
    network_moved_to_a_public_peer(s, direct_after=20, relay_refuses=True)


def direct_link_opens_last_on_mobile_data(s):
    """C34 — C36, the other network being mobile data: that pair races its relay at every reach."""
    network_moved_to_a_public_peer(s, direct_after=20, relay_refuses=True, cellular=True)


def tries_for_direct(s, name):
    """What `name`'s log says of its tries for a direct link since its call came back: the tries, and the punches it asked
    relays to introduce for them (what they cost a relay)."""
    with open(os.path.join(s.out, f"{s.name}-{name}.log"), errors="replace") as log:
        lines = log.read().splitlines()
    back = max((i for i, line in enumerate(lines) if "live paths: reconnected" in line), default=0)
    return {"tries": sum("direct upgrade attempt=" in line for line in lines[back:]),
            "punches_asked": sum("upgrade punch via relay=" in line for line in lines[back:])}


def direct_again_after_a_reconnect(s):
    """C30 — C22 behind routers that drop what nobody asked for, as a home router does: the first punch lands."""
    direct_again(s, DIRECT_AGAIN_S)


def direct_again_past_a_router_that_remembers(s):
    """C31 — C30 behind routers without that firewall. The reconnect dials the peer's old address first; the peer's
    router remembers those datagrams for 30 s and gives the peer's own ones another port meanwhile, so the first two
    punches miss. The third comes after that and lands, unless the router still gives the old port out (its clean-up of
    expired entries runs once a minute at the slowest): then the call stays on the relay. Either way the sound goes on."""
    direct_again(s, DIRECT_AGAIN_LAST_S, firewall=False, may_stay=True)


def direct_again_for_the_called(s):
    """C32 — C30, but the device that moves was called (C24): the caller punches, through a relay the called one came
    back by."""
    direct_again(s, DIRECT_AGAIN_S, mover_calls=False)


def relay_refuses_the_reconnect(s):
    """C33 — C29 with a relay that refuses the circuit the reconnect asks for: the direct dial goes on beside it, and
    brings the call back once the direct way opens."""
    network_moved_to_a_public_peer(s, direct_after=4, relay_refuses=True)


def link_lost_for_good(s):
    """C5 — a 1:1 call on a LAN; one device loses its network for good. Past the reconnect window (30 s) the call
    ends on the side still online, as dropped, and on the cut-off side too."""
    seeds, ips = lan(s, ["a", "b"])
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, _ = place_and_answer(s, a, b)
    cut("a")
    ended = until([a, b], lambda st: all(call_row(x, call_id).get("state") == "Ended" for x in st.values()), 60,
                  step=1.0)
    for name, state in ended.items():
        s.expect(f"{name}: the call ended", call_row(state, call_id).get("state") == "Ended", state)
    s.results["end_reasons"] = {n: call_row(st, call_id).get("end_reason") for n, st in ended.items()}
    mend("a")


def calling_each_other(s):
    """C6 — both press Call before either invite lands. Each keeps the lower call id: one call, no ring, both in."""
    seeds, ips = lan(s, ["a", "b"])
    a, b = devices(s, ["a", "b"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"])])
    a.send(cmd="call", to=[b.account])
    b.send(cmd="call", to=[a.account])
    placed = [a.wait("call", 20), b.wait("call", 20)]
    s.expect("both calls are placed", all(p.get("ok") for p in placed), placed)
    winner = min(p.get("call_id", "") for p in placed)
    states = until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    for name, state in states.items():
        s.expect(f"{name}: in the call", in_call(state), state)
        s.expect(f"{name}: the one call is the lower id", state.get("active_call_id") == winner, state)
        s.expect(f"{name}: nothing rings", not state.get("ringing"), state)
    steady(s, [a, b], seconds=3)
    hang_up(s, a, b, winner)


def two_then_three(s, roster_first=False):
    """C7 — a group call of three on a LAN, a serving node outside. The first answer makes a 1:1 call (the pair); the
    third's answer moves the call onto the relay (V050), the pair's media closing at the seat's commit (S5e step 7).
    Expect each in the call on the relay, hearing the two others, and the two who were on the pair heard through the
    move with no gap past 2 s. `roster_first`: C37."""
    names = ["a", "b", "c"]
    seeds, ips = behind_nats(s, names, "cone", routed=True) if roster_first else lan(s, names)
    a, b, c = devices(s, names, seeds)
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for node in (a, b, c):
        node.group("g1", [a, b, c])
    placed = a.call(b, c, group_id="g1")
    s.expect("the group call is placed", placed.get("ok"), placed)
    call_id = placed.get("call_id")
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    pair = until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    for name, state in pair.items():
        s.expect(f"{name}: in the call (two joined)", in_call(state), state)
    s.results["pair_path"] = {n: st.get("media_path") for n, st in pair.items()}
    for node in (a, b):
        node.watch()
    if roster_first:
        late = a.late_accepts(LATE_ACCEPT_MS)
        s.expect("accepts reach the caller late", late.get("ok"), late)
    c.accept()
    three = until([a, b, c], lambda st: all(in_call(x) and x.get("media_path") == "hop" and len(publishers(x)) >= 2
                                            for x in st.values()), 60)
    for name, state in three.items():
        s.expect(f"{name}: in the call on the relay", in_call(state) and state.get("media_path") == "hop", state)
    time.sleep(3)
    for node in (a, b):
        st = node.state()
        s.expect(f"{node.name}: no gap past 2000 ms over the move", 0 < watch(st).get("max_gap_ms", -1) <= 2000,
                 watch(st))
    steady(s, [a, b, c], seconds=5, publishers=2)
    for node in (a, b, c):
        node.leave()
    ended = until([a, b, c], lambda st: all(x.get("phase") == "Idle" for x in st.values()), 20)
    for name, state in ended.items():
        s.expect(f"{name}: idle after leaving", state.get("phase") == "Idle", state)
    s.results["call_id"] = call_id


def linked_to_their_node(s, nodes):
    """Each of `nodes` holds the link to its person's node that it makes at its start."""
    deadline = time.monotonic() + 20
    for node in nodes:
        if s.versions.get(node.name) == "old":
            continue  # it knows the node as a seed, and links to it when it needs one
        up = 0
        while up < 1 and time.monotonic() < deadline:
            up = node.command("snapshot", 10, cmd="snapshot").get("own_nodes_up", 0)
            time.sleep(0.1)
        s.expect(f"{node.name}: linked to its node", up >= 1, up)


def room_without_internet(s, without=(), own=False):
    """C38 — C7 in a room: a serving node on the same LAN, no router, no internet. Each device holds the node as its
    seed (a link to it at its private address), but those of `without`, which know nothing of it. `own`: the node is
    their person's instead, in no list of seeds."""
    n = s.net
    n.bridge("lan1")
    n.host("relay1", "lan1", "10.1.0.10/24")
    seeds = [s.addr(s.node("relay1", "relay1", "--serve"), "10.1.0.10")]
    names = ["a", "b", "c"]
    ips = {name: f"10.1.0.{i + 2}" for i, name in enumerate(names)}
    for name in names:
        n.host(name, "lan1", f"{ips[name]}/24")
    a, b, c = devices(s, names, [] if own else seeds, without={name: seeds for name in without},
                      own=seeds if own else ())
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for node in (a, b, c):
        node.group("g1", [a, b, c])
    # An open app holds a link to its node while idle; a lab device makes its own at a call. So a short call to each.
    for other in (b, c):
        first = a.call(other)
        s.expect("the first call is placed", first.get("ok"), first)
        until([other], lambda st: all(x.get("ringing") for x in st.values()), 20)
        a.leave()
        until([a, other], lambda st: all(x.get("phase") == "Idle" and not x.get("ringing") for x in st.values()), 20)
    placed = a.call(b, c, group_id="g1")
    s.expect("the group call is placed", placed.get("ok"), placed)
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    c.accept()
    began = time.monotonic()
    if not without:
        three = until([a, b, c], lambda st: all(in_call(x) and x.get("media_path") == "hop" and len(publishers(x)) >= 2
                                                for x in st.values()), 60)
        s.results["on_the_relay_after_s"] = round(time.monotonic() - began, 1)
        for name, state in three.items():
            s.expect(f"{name}: in the call on the relay", in_call(state) and state.get("media_path") == "hop", state)
        steady(s, [a, b, c], seconds=5, publishers=2)
        return
    if "b" in without:
        second_leaves_for_the_node(s, a, b, c, began)
        return
    left = until([c], lambda st: all(x.get("phase") == "Idle" for x in st.values()), 10)["c"]
    s.expect("c: told it cannot be in the call", left.get("phase") == "Idle", left)
    # The two others wait for no relay: their call reads Live again at once, on the link they had.
    two = until([a, b], lambda st: all(in_call(x) and x.get("media_status") == "Live" and x.get("media_take") == "None"
                                       for x in st.values()), 60)
    s.results["live_again_after_s"] = round(time.monotonic() - began, 1)
    s.expect("the two others' call reads Live again within 5 s", time.monotonic() - began < 5, two)
    steady(s, [a, b], seconds=5, publishers=1)
    for node in (a, b):
        state = node.state()
        s.expect(f"{node.name}: still Live", state.get("media_status") == "Live", state)


def room_with_a_guest_who_does_not_know_the_node(s):
    """C39 — C38, but the third device has no link to the node: it alone is refused, and the two others go on
    as they were."""
    room_without_internet(s, without=("c",))


def own_node_in_the_room(s):
    """C45 — C38, the node being one each device's person owns (V071): no seed, no directory lists it."""
    room_without_internet(s, own=True)


def second_leaves_for_the_node(s, a, b, c, began):
    """C52's end: the first who answered cannot use the node, the one who answers now can. The caller and the third take
    the node, and the first alone is told."""
    until([a, c], lambda st: all(in_call(x) and x.get("media_path") == "hop" and x.get("media_status") == "Live"
                                 and publishers(x) for x in st.values()), 30)
    s.results["on_the_relay_after_s"] = round(time.monotonic() - began, 1)
    left = until([b], lambda st: all(x.get("phase") == "Idle" for x in st.values()), 45)["b"]
    s.results["told_after_s"] = round(time.monotonic() - began, 1)
    s.expect("b: told it cannot be in the call", left.get("phase") == "Idle", left)
    for node in (a, c):
        state = node.state()
        s.expect(f"{node.name}: in the call on the relay", in_call(state) and state.get("media_path") == "hop", state)
    steady(s, [a, c], seconds=5, publishers=1)


def own_node_the_second_does_not_know(s):
    """C52 — C46, but the device that does not know the node is the one that answered first."""
    room_without_internet(s, without=("b",), own=True)


def own_node_with_two_addresses(s, cold=()):
    """C53 — three devices at home on the LAN of their person's node, whose record names the router's public address
    first and the LAN one after it; the router does not lead the LAN to its own public address. There is no other relay.
    The devices are parked at the node (not those in `cold`), so the call is on it whatever address is named."""
    names = ["a", "b", "c"]
    _, ips = lan(s, names, relays=0)
    s.net.host("own", "lan1", "10.1.0.10/24", "10.1.0.1")
    node = s.node("own", "own", "--serve")
    a, b, c = devices(s, names, [], own=[s.addr(node, "11.0.0.2") + "," + s.addr(node, "10.1.0.10")], cold=cold)
    linked_to_their_node(s, [n for n in (a, b, c) if n.name not in cold])
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for device in (a, b, c):
        device.group("g1", [a, b, c])
    placed = a.call(b, c, group_id="g1")
    s.expect("the group call is placed", placed.get("ok"), placed)
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    c.accept()
    began = time.monotonic()
    three = until([a, b, c], lambda st: all(in_call(x) and x.get("media_path") == "hop" and len(publishers(x)) >= 2
                                            for x in st.values()), 60)
    s.results["on_the_relay_after_s"] = round(time.monotonic() - began, 1)
    for name, state in three.items():
        s.expect(f"{name}: in the call on the relay", in_call(state) and state.get("media_path") == "hop", state)
    steady(s, [a, b, c], seconds=5, publishers=2)


def own_node_with_two_addresses_not_parked(s):
    """C54 — C53, but the third device is not parked at the node: it is told the public address, and its mesh reaches
    the node at the LAN one, which it knows too."""
    own_node_with_two_addresses(s, cold=("c",))


def own_node_a_guest_does_not_know(s):
    """C46 — C45, but the third device does not know the node."""
    room_without_internet(s, without=("c",), own=True)


def own_node_on_the_callers_computer(s):
    """C55 — C45 on a LAN with a router and no relay outside, but the node runs on the caller's computer, on another
    port. The caller's records name that computer's LAN address, then the loopback one, where its device is parked; the
    two others know the node at the LAN address."""
    names = ["a", "b", "c"]
    _, ips = lan(s, names, relays=0)
    node = s.node("own", "a", "--serve", "--port", "4002")

    def at(ip):
        return s.addr(node, ip).replace("/udp/4001/", "/udp/4002/")

    on_lan = at(ips["a"])
    on_a = on_lan + "," + at("127.0.0.1")
    a, b, c = devices(s, names, [], own=[on_a, on_lan], without={"a": [on_lan], "b": [on_a], "c": [on_a]})
    linked_to_their_node(s, [a, b, c])
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for device in (a, b, c):
        device.group("g1", [a, b, c])
    placed = a.call(b, c, group_id="g1")
    s.expect("the group call is placed", placed.get("ok"), placed)
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    c.accept()
    began = time.monotonic()
    three = until([a, b, c], lambda st: all(in_call(x) and x.get("media_path") == "hop" and len(publishers(x)) >= 2
                                            for x in st.values()), 60)
    s.results["on_the_relay_after_s"] = round(time.monotonic() - began, 1)
    for name, state in three.items():
        s.expect(f"{name}: in the call on the relay", in_call(state) and state.get("media_path") == "hop", state)
    steady(s, [a, b, c], seconds=5, publishers=2)


def room_and_relays_that_are_gone(s, without=(), own=False, cold=()):
    """C38's room for C40 to C42: three devices and the node, each device knowing first three public relays that no
    longer answer (a router that leads nowhere), then the node (not those in `without`). `own`: as in C45;
    `cold`: devices that make no link to it at their start."""
    n = s.net
    n.bridge("lan1")
    n.host("r", "lan1", "10.1.0.1/24")
    gone = []
    for i in range(3):
        n.bridge(f"far{i}")
        n.host(f"far{i}", f"far{i}", f"11.0.{i + 1}.2/24")
        gone.append(s.addr(s.node(f"far{i}", f"far{i}", "--serve"), f"11.0.{i + 1}.2"))
    n.host("relay1", "lan1", "10.1.0.10/24", gateway="10.1.0.1")
    room = s.addr(s.node("relay1", "relay1", "--serve"), "10.1.0.10")
    names = ["a", "b", "c"]
    ips = {name: f"10.1.0.{i + 2}" for i, name in enumerate(names)}
    for name in names:
        n.host(name, "lan1", f"{ips[name]}/24", gateway="10.1.0.1")
    a, b, c = devices(s, names, gone if own else gone + [room], without={name: [room] for name in without},
                      own=[room] if own else (), cold=cold)
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for node in (a, b, c):
        node.group("g1", [a, b, c])
    return a, b, c


def room_with_relays_that_are_gone(s):
    """C41 — the group call comes before any of the relays that are gone was missed, and the third device knows nothing
    of the node. The caller asks its relays in turn and comes to the node; the third may not dial it, says so to each of
    the caller's attaches, and is refused with the reason, long before its own wait for the relay (45 s) runs out. The
    relays it names are ones the caller could not take, so the call does not leave the node for them."""
    a, b, c = room_and_relays_that_are_gone(s, without=("c",))
    placed = a.call(b, c, group_id="g1")
    s.expect("the group call is placed", placed.get("ok"), placed)
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    c.accept()
    began = time.monotonic()
    ended = lambda x: any(call.get("end_reason") for call in x.get("calls", []))
    until([c], lambda st: all(in_call(x) or ended(x) for x in st.values()), 10)
    left = until([c], lambda st: all(x.get("phase") == "Idle" for x in st.values()), 60)["c"]
    s.results["told_after_s"] = round(time.monotonic() - began, 1)
    s.results["end_reason"] = [call.get("end_reason") for call in left.get("calls", [])]
    s.expect("c: told within 14 s that it cannot be in the call", time.monotonic() - began < 14, left)


def group_in_the_room(s, a, b, c, within, rings_for=0):
    """The group call of C40 and C42: all three are on the node's relay `within` seconds of the third's answer, which
    comes once it rang `rings_for` seconds."""
    placed = a.call(b, c, group_id="g1")
    s.expect("the group call is placed", placed.get("ok"), placed)
    rang = time.monotonic()
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    time.sleep(max(0.0, rang + rings_for - time.monotonic()))
    s.results["rang_for_s"] = round(time.monotonic() - rang, 1)
    c.accept()
    began = time.monotonic()
    # The caller's way to the relay: until the node seats someone (its path reads "hop" as soon as the move begins).
    node = next(n for n in s.nodes if n.name == "relay1")
    while node.command("snapshot", 10, cmd="snapshot").get("relay_participants", 0) < 1 \
            and time.monotonic() - began < within + 15:
        time.sleep(0.1)
    s.results["first_seat_after_s"] = round(time.monotonic() - began, 1)
    three = until([a, b, c], lambda st: all(in_call(x) and x.get("media_path") == "hop" and len(publishers(x)) >= 2
                                            for x in st.values()), within + 15)
    took = time.monotonic() - began
    s.results["on_the_relay_after_s"] = round(took, 1)
    for name, state in three.items():
        s.expect(f"{name}: on the node's relay, hearing both", in_call(state) and state.get("media_path") == "hop"
                 and len(publishers(state)) >= 2, state)
    s.expect(f"within {within} s", took < within, round(took, 1))


def room_before_any_relay_was_missed(s):
    """C40 — every device knows the node, listed after the three relays that are gone, and the call comes before any of
    them was missed. The caller asks its relays in turn and comes to the node; the two others have no link to it, and
    dial it where it was set on them (V035)."""
    group_in_the_room(s, *room_and_relays_that_are_gone(s), within=15)


def room_whose_gone_relays_were_missed(s):
    """C42 — every device knows the node, and each has missed the relays that are gone before the group call (the caller
    rang the two others for a moment, which has all three look for a relay). No one outside is heard, so the mesh holds
    none of them down; they go after the node all the same, and the call is on it as soon as the third joins."""
    a, b, c = room_and_relays_that_are_gone(s)
    miss_the_relays_that_are_gone(a, b, c)
    group_in_the_room(s, a, b, c, within=5)


def miss_the_relays_that_are_gone(a, b, c):
    """The caller rings the two others for a moment, which has all three look for a relay and miss those."""
    for other in (b, c):
        a.call(other)
        until([other], lambda st: all(x.get("ringing") for x in st.values()), 20)
        a.leave()
        until([a, other], lambda st: all(x.get("phase") == "Idle" and not x.get("ringing") for x in st.values()), 20)
    time.sleep(12)  # each dial gives up after 8 s, and the three begin 1.5 s apart


def own_node_past_relays_that_are_gone(s):
    """C47 — C40's relays that are gone, none missed yet, and the node of C45; the third answers at once. The caller
    asked them all as it rang (V071 4), so its walk waits for no more than those questions' 5 s."""
    a, b, c = room_and_relays_that_are_gone(s, own=True)
    linked_to_their_node(s, [a, b, c])
    group_in_the_room(s, a, b, c, within=7)


def own_node_after_a_long_ring(s):
    """C48 — C47, the third answering after 6 s: every question has ended, and the walk waits for none."""
    a, b, c = room_and_relays_that_are_gone(s, own=True)
    linked_to_their_node(s, [a, b, c])
    group_in_the_room(s, a, b, c, within=2, rings_for=6)


def own_node_nobody_has_a_link_to(s, rings_for=0):
    """C56 — C47, but no device has a link to the node: the caller asks it at the address of its own record, which is
    in its own subnet (V071 3), and that makes the link."""
    a, b, c = room_and_relays_that_are_gone(s, own=True, cold=("a", "b", "c"))
    group_in_the_room(s, a, b, c, within=2 if rings_for else 7, rings_for=rings_for)


def own_node_nobody_has_a_link_to_after_a_long_ring(s):
    """C57 — C56, the third answering after 6 s."""
    own_node_nobody_has_a_link_to(s, rings_for=6)


def third_is_told_while_two_are_on_the_node(s, a, b, c, began):
    """C58's end: the two are on the node, hearing each other, while the third tries; then it is told."""
    on_the_node = lambda x: in_call(x) and x.get("media_status") == "Live" and x.get("media_path") == "hop"
    until([a, b], lambda st: all(on_the_node(x) for x in st.values()), 5)
    s.results["two_on_the_relay_after_s"] = round(time.monotonic() - began, 1)
    ended = lambda x: x.get("phase") == "Idle" and any(call.get("end_reason") for call in x.get("calls", []))
    left = c.state()
    while not ended(left) and time.monotonic() - began < 45:
        for node in (a, b):
            state = node.state()
            s.expect(f"{node.name}: on the node, Live, while the third tries", on_the_node(state), state)
        time.sleep(0.2)
        left = c.state()
    s.results["told_after_s"] = round(time.monotonic() - began, 1)
    s.results["end_reasons"] = [call.get("end_reason") for call in left.get("calls", [])]
    s.expect("c: told it cannot be in the call", ended(left), left)
    s.expect("within 18 s", time.monotonic() - began < 18, s.results["told_after_s"])
    steady(s, [a, b], seconds=5, publishers=1)


def own_node_that_answers_no_guest(s, cold=()):
    """C58 — C45, but the node stops hearing the third device while it rings. That device has the node in its own list,
    so it dials it, three times of 5 s at most (the first and the owner's two hints to try again); then it is told that
    it cannot be in the call. The two others are on the node all that while, hearing each other."""
    n = s.net
    n.bridge("lan1")
    n.host("relay1", "lan1", "10.1.0.10/24")
    room = s.addr(s.node("relay1", "relay1", "--serve"), "10.1.0.10")
    names = ["a", "b", "c"]
    ips = {name: f"10.1.0.{i + 2}" for i, name in enumerate(names)}
    for name in names:
        n.host(name, "lan1", f"{ips[name]}/24")
    if cold:
        drop_udp_from("relay1", ips["c"])
    a, b, c = devices(s, names, [], own=[room], cold=cold)
    linked_to_their_node(s, [node for node in (a, b, c) if node.name not in cold])
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for node in (a, b, c):
        node.group("g1", [a, b, c])
    placed = a.call(b, c, group_id="g1")
    s.expect("the group call is placed", placed.get("ok"), placed)
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    if not cold:
        drop_udp_from("relay1", ips["c"])
    c.accept()
    began = time.monotonic()
    third_is_told_while_two_are_on_the_node(s, a, b, c, began)


def own_node_that_never_answers_a_guest(s):
    """C59 — C58, but the node never heard the third device, which has no link to it."""
    own_node_that_answers_no_guest(s, cold=("c",))


def own_node_and_relays_missed_before(s):
    """C49 — C47, each device having missed the relays that are gone before the group call (C42)."""
    a, b, c = room_and_relays_that_are_gone(s, own=True)
    miss_the_relays_that_are_gone(a, b, c)
    group_in_the_room(s, a, b, c, within=7)


def own_node_on_the_internet(s, seed=True):
    """C50 — three devices, each behind its own cone NAT, that share a person's node on a public address, and a seed in
    reach: the group call goes over the seed, and the node carries nothing (V071 3: a seed has the upload for it).
    Without the `seed` (C51), over the node."""
    names = ["a", "b", "c"]
    seeds, ips = behind_nats(s, names, "cone", relays=1 if seed else 0)
    s.net.host("own", "inet0", "11.0.0.50/24")
    own = s.node("own", "own", "--serve")
    a, b, c = devices(s, names, seeds, own=[s.addr(own, "11.0.0.50")])
    linked_to_their_node(s, [a, b, c])
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for node in (a, b, c):
        node.group("g1", [a, b, c])
    placed = a.call(b, c, group_id="g1")
    s.expect("the group call is placed", placed.get("ok"), placed)
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    c.accept()
    began = time.monotonic()
    three = until([a, b, c], lambda st: all(in_call(x) and x.get("media_path") == "hop" and len(publishers(x)) >= 2
                                            for x in st.values()), 60)
    s.results["on_the_relay_after_s"] = round(time.monotonic() - began, 1)
    for name, state in three.items():
        s.expect(f"{name}: in the call on the relay", in_call(state) and state.get("media_path") == "hop", state)
    seats = {n.name: n.command("snapshot", 10, cmd="snapshot").get("relay_participants", 0)
             for n in s.nodes if n.name in ("relay1", "own")}
    s.results["seats"] = seats
    s.expect("all three on the seed, none on the node" if seed else "all three on the node",
             seats == ({"relay1": 3, "own": 0} if seed else {"own": 3}), seats)
    steady(s, [a, b, c], seconds=5, publishers=2)


def own_node_alone_on_the_internet(s):
    """C51 — C50 with no seed: the person's node is the only relay there is, for circuits and for the group."""
    own_node_on_the_internet(s, seed=False)


def own_node_at_a_hostname(s, without=("c",), nobody=(), unheard=False):
    """C61 — C51, the person's node set by a hostname, which every device can look up; the third device does not know the
    node, and learns of it from the call. The three are in the call on the node. `unheard`: the node hears nothing of the
    third device, which is told that it cannot be in the call; the two others are on the node all that while."""
    names = ["a", "b", "c"]
    _, ips = behind_nats(s, names, "cone", relays=0)
    s.net.host("own", "inet0", "11.0.0.50/24")
    own = s.node("own", "own", "--serve")
    with open("/etc/hosts", "a", encoding="utf-8") as hosts:  # the container's: every namespace reads it
        hosts.write("11.0.0.50 node.lab\n")
    named = s.addr(own, "11.0.0.50").replace("/ip4/11.0.0.50/", "/dns4/node.lab/")
    if unheard:
        drop_udp_from("own", "11.0.0.102")  # the third device's router
    a, b, c = devices(s, names, [], own=[named], without={name: [named] for name in without}, nobody=nobody)
    linked_to_their_node(s, [n for n in (a, b, c) if n.name not in without])
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for node in (a, b, c):
        node.group("g1", [a, b, c])
    placed = a.call(b, c, group_id="g1")
    s.expect("the group call is placed", placed.get("ok"), placed)
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    c.accept()
    began = time.monotonic()
    if unheard:
        third_is_told_while_two_are_on_the_node(s, a, b, c, began)
        return
    three = until([a, b, c], lambda st: all(in_call(x) and x.get("media_path") == "hop" and len(publishers(x)) >= 2
                                            for x in st.values()), 60)
    s.results["on_the_relay_after_s"] = round(time.monotonic() - began, 1)
    for name, state in three.items():
        s.expect(f"{name}: in the call on the relay", in_call(state) and state.get("media_path") == "hop", state)
    steady(s, [a, b, c], seconds=5, publishers=2)


def own_node_a_guest_asks_late(s):
    """C62 — C61, but the third device's person lets nobody connect directly: it asks the node only once it has
    answered, and is in the call on it all the same."""
    own_node_at_a_hostname(s, nobody=("c",))


def own_node_that_never_answers_a_guest_who_asks_late(s):
    """C63 — C62, but the node hears nothing of the third device: it is told within C58's time."""
    own_node_at_a_hostname(s, nobody=("c",), unheard=True)


def group_moves_to_a_relay_in_the_room(s, without=()):
    """C43 — a group call of three on one LAN, on the relay outside; the caller stops hearing that relay, and the two
    others still do. The caller moves the call to a node on the devices' own LAN, and the two leave the seats they hold
    and follow: each has the node set on it at that address (V035). `without`: devices that do not know the node."""
    names = ["a", "b", "c"]
    seeds, ips = lan(s, names)
    s.net.host("room", "lan1", "10.1.0.10/24", "10.1.0.1")
    room = s.node("room", "room", "--serve")
    seeds = seeds + [s.addr(room, "10.1.0.10")]
    a, b, c = devices(s, names, seeds, without={name: seeds[1:] for name in without})
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for node in (a, b, c):
        node.group("g1", [a, b, c])
    placed = a.call(b, c, group_id="g1")
    s.expect("the group call is placed", placed.get("ok"), placed)
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    c.accept()

    def seated(relay):
        return relay.command("snapshot", 10, cmd="snapshot").get("relay_participants", 0)

    outside = next(n for n in s.nodes if n.name == "relay1")
    until([a, b, c], lambda st: all(in_call(x) and len(publishers(x)) >= 2 for x in st.values()), 60)
    s.expect("the three are on the relay outside", seated(outside) >= 3 and seated(room) == 0,
             {"outside": seated(outside), "room": seated(room)})
    drop_udp_from("a", "11.0.0.10")
    moved = time.monotonic()
    follow = [n for n in (a, b, c) if n.name not in without]
    while time.monotonic() - moved < 60 and seated(room) < len(follow):
        time.sleep(0.25)
    s.results["on_the_room_relay_after_s"] = round(time.monotonic() - moved, 1)
    s.results["seated"] = {"outside": seated(outside), "room": seated(room)}
    for node in follow:
        state = node.state()
        s.expect(f"{node.name}: in the call", in_call(state) and state.get("media_path") == "hop", state)
    s.expect("each who knows the node is on it", seated(room) == len(follow), s.results["seated"])
    left = [n for n in (a, b, c) if n.name in without]
    told = until(left, lambda st: all(x.get("phase") == "Idle" for x in st.values()), 60) if left else {}
    if left:
        s.results["told_after_s"] = round(time.monotonic() - moved, 1)
    for name, state in told.items():
        s.results["end_reason"] = [call.get("end_reason") for call in state.get("calls", [])]
        s.expect(f"{name}: told that it cannot be in the call", state.get("phase") == "Idle", state)
    steady(s, follow, seconds=5, publishers=len(follow) - 1)


def group_moves_past_a_guest_who_does_not_know_the_relay(s):
    """C44 — C43, but the third device does not know the node: it leaves its seat, dials nothing, says so, and is told;
    the two others go on at the node."""
    group_moves_to_a_relay_in_the_room(s, without=("c",))


def roster_overtakes_the_accept(s):
    """C37 — C7, each device behind its own NAT and the relay some round trips away; the third's CallAccept reaches the
    caller after the roster that has them in, and once more while the caller's own attach to the relay is under way. The
    caller moves onto the relay all the same: it hears the two others and they hear it."""
    two_then_three(s, roster_first=True)


def group_member_moves(s, mover="c"):
    """C25 — a group call of three on the relay, each device behind its own cone NAT; one of the invited goes to another
    network (as C22's: its interface goes down, a moment later another comes up behind another NAT, and the app says
    so). Its link to the relay goes with the old address. The two others hear each other on, with no gap past 1 s; the
    one who moved is in the same call again within NETWORK_MOVE_S, hearing both and heard by both."""
    names = ["a", "b", "c"]
    seeds, ips = behind_nats(s, names, "cone", routed=True)
    s.net.bridge("mobile")
    s.net.router("r4", "mid", "11.0.0.150/24", "mobile", "10.9.0.1/24", "cone")
    s.net.service_routes("r4")
    a, b, c = nodes = devices(s, names, seeds)
    introduce([(n, ips[n.name]) for n in nodes])
    for node in nodes:
        node.group("g1", nodes)
    placed = a.call(b, c, group_id="g1")
    s.expect("the group call is placed", placed.get("ok"), placed)
    call_id = placed.get("call_id")
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    until([a, b], lambda st: all(in_call(x) for x in st.values()), 60)
    c.accept()
    three = until(nodes, lambda st: all(in_call(x) and x.get("media_path") == "hop" and len(publishers(x)) >= 2
                                        for x in st.values()), 60)
    s.expect("three on the relay", all(in_call(x) and x.get("media_path") == "hop" for x in three.values()), three)
    if not all(in_call(x) for x in three.values()):
        return
    steady(s, nodes, seconds=5, publishers=2)
    moving = next(n for n in nodes if n.name == mover)
    others = [n for n in nodes if n is not moving]
    for node in nodes:
        node.watch()  # from before the change: what the two who stay miss in it counts
    sh(f"ip -n {mover} link set eth0 down")
    time.sleep(NETWORK_GAP_S)
    s.net.attach(mover, "mobile0", "mobile", "10.9.0.2/24", "10.9.0.1")
    moving.network()
    moved = time.monotonic()
    before = {node.name: stream_rx(node.state()) for node in nodes}

    def hears_two(name, state):
        since = [rx - before[name].get(stream, 0) for stream, rx in stream_rx(state).items()]
        return in_call(state) and len([v for v in since if v > FRAMES_PER_SECOND]) >= 2

    back = {}
    states = {}
    while time.monotonic() - moved < NETWORK_MOVE_S and len(back) < len(nodes):
        for node in nodes:
            states[node.name] = node.state()
            if node.name not in back and hears_two(node.name, states[node.name]):
                back[node.name] = round(time.monotonic() - moved, 1)
        time.sleep(0.1)
    s.results["back_after_s"] = back
    for node in nodes:
        s.expect(f"{node.name}: hears the two others again within {NETWORK_MOVE_S} s", node.name in back,
                 states[node.name])
        s.expect(f"{node.name}: the same call", call_row(states[node.name], call_id).get("state") == "Joined",
                 states[node.name])
    for node in others:
        gaps = watch(states[node.name])
        s.expect(f"{node.name}: no gap past 1000 ms (the two who stayed)", 0 < gaps.get("max_gap_ms", -1) <= 1000, gaps)
    steady(s, nodes, seconds=5, publishers=2)
    for node in nodes:
        node.leave()
    ended = until(nodes, lambda st: all(x.get("phase") == "Idle" for x in st.values()), 20)
    for name, state in ended.items():
        s.expect(f"{name}: idle after leaving", state.get("phase") == "Idle", state)


def group_owner_moves(s):
    """C26 — C25, but the one who moves is the call's owner (the caller), whose word names the group's relay."""
    group_member_moves(s, mover="a")


def owner_dies_with_relay(s):
    """C8 — a group call of three on a relay; the call's owner (the earliest joined: the caller) and that relay die at
    once. The two left lose their seat; past the gone window each probes the owner and the other (S5e 6d), finds the
    owner gone and the other there, and the hand-over moves the group to the other relay. Expect the two in the call
    again, hearing each other."""
    seeds, ips = lan(s, ["a", "b", "c"], relays=2)
    a, b, c = devices(s, ["a", "b", "c"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for node in (a, b, c):
        node.group("g1", [a, b, c])
    placed = a.call(b, c, group_id="g1")
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    c.accept()
    three = until([a, b, c], lambda st: all(in_call(x) and x.get("media_path") == "hop" and len(publishers(x)) >= 2
                                            for x in st.values()), 60)
    s.expect("three on the relay", all(in_call(x) and x.get("media_path") == "hop" for x in three.values()), three)
    if not all(in_call(x) for x in three.values()):
        return
    relays = [n for n in s.nodes if n.name.startswith("relay")]
    # The owner and the group's relay die together. Which relay the group took is the owner's pick: kill the one whose
    # media relay seats the three.
    on = [r for r in relays if r.command("snapshot", 10, cmd="snapshot").get("relay_participants", 0) >= 3]
    s.results["group_relay"] = [r.name for r in on]
    died = time.monotonic()
    a.kill()
    for relay in on[:1] or relays[:1]:
        relay.kill()
    for node in (b, c):
        node.watch()
    again = until([b, c], lambda st: all(in_call(x) and len([v for v in stream_rx(x).values() if v > 25]) >= 1
                                         for x in st.values()), 120, step=1.0)
    s.results["recovered_after_s"] = round(time.monotonic() - died, 1)
    for name, state in again.items():
        s.expect(f"{name}: in the call again, hearing the other", in_call(state) and
                 len([v for v in stream_rx(state).values() if v > 25]) >= 1, state)
    s.results["call_id"] = placed.get("call_id")


def last_one_stays(s):
    """C9 — a group call of three on the relay; two leave. The last one stays in the call, waiting for the others
    (V053: "Waiting for others…", 2 min); one of those who left joins again while it lasts, from the group's call
    button (a join request answered with the mid-call invite). Expect the two in the call again, hearing each other."""
    seeds, ips = lan(s, ["a", "b", "c"])
    a, b, c = devices(s, ["a", "b", "c"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for node in (a, b, c):
        node.group("g1", [a, b, c])
    placed = a.call(b, c, group_id="g1")
    call_id = placed.get("call_id")
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.accept()
    until([a, b], lambda st: all(in_call(x) for x in st.values()), 45)
    c.accept()
    three = until([a, b, c], lambda st: all(in_call(x) and len(publishers(x)) >= 2 for x in st.values()), 60)
    s.expect("three in the call", all(in_call(x) for x in three.values()), three)
    a.leave()
    b.leave()
    alone = until([c], lambda st: st["c"].get("alone_until_ms", 0) > 0, 30)["c"]
    s.expect("c: still in the call, waiting for the others", alone.get("phase") == "InCall" and
             alone.get("alone_until_ms", 0) > 0 and call_row(alone, call_id).get("state") == "Joined", alone)
    rejoined = b.call(a, c, group_id="g1")  # the group's call button: the call is joinable, so it joins it
    s.expect("b joins the call again", rejoined.get("ok"), rejoined)
    back = until([b, c], lambda st: all(in_call(x) and x.get("active_call_id") == call_id for x in st.values()), 45)
    for name, state in back.items():
        s.expect(f"{name}: in the same call", in_call(state) and state.get("active_call_id") == call_id, state)
    s.expect("c: no longer alone", back["c"].get("alone_until_ms", 0) == 0, back["c"])
    steady(s, [b, c], seconds=4)
    for node in (b, c):
        node.leave()
    ended = until([b, c], lambda st: all(x.get("phase") == "Idle" for x in st.values()), 20)
    for name, state in ended.items():
        s.expect(f"{name}: idle after leaving", state.get("phase") == "Idle", state)


def two_answer_at_once(s):
    """C10 — a group call of three; both invitees answer at the same moment. The owner may count two at the first
    answer and start the pair with that one, then three at the second and take the relay, closing the pair it was
    connecting (LS009 change 7) while the first still counts two. That one waits for the group's relay and takes the
    one the owner named (change 1, amended 2026-12-11; a consumer's lab saw it end the call about 1 run in 17). Expect
    all three in the call on the relay, each hearing the two others."""
    seeds, ips = lan(s, ["a", "b", "c"])
    a, b, c = devices(s, ["a", "b", "c"], seeds)
    introduce([(a, ips["a"]), (b, ips["b"]), (c, ips["c"])])
    for node in (a, b, c):
        node.group("g1", [a, b, c])
    placed = a.call(b, c, group_id="g1")
    call_id = placed.get("call_id")
    until([b, c], lambda st: all(x.get("ringing") for x in st.values()), 20)
    b.send(cmd="accept")
    c.send(cmd="accept")
    s.expect("both answer", b.wait("accept", 15).get("ok") and c.wait("accept", 15).get("ok"), "")
    three = until([a, b, c], lambda st: all(in_call(x) and x.get("media_path") == "hop" and len(publishers(x)) >= 2
                                            for x in st.values()), 75)
    for name, state in three.items():
        s.expect(f"{name}: in the call on the relay", in_call(state) and state.get("media_path") == "hop", state)
        s.expect(f"{name}: the call did not end", call_row(state, call_id).get("state") == "Joined", state)
    steady(s, [a, b, c], seconds=4, publishers=2)
    for node in (a, b, c):
        node.leave()
    until([a, b, c], lambda st: all(x.get("phase") == "Idle" for x in st.values()), 20)


def missed_add(s, caller_name):
    """Four devices on a LAN, a serving node outside; d was added to the group, and c missed the add: c's copy of the
    list (epoch 1) lacks d, the others' (epoch 2) have it. Nothing catches up in the lab, so c stays behind the whole
    call. `caller_name` calls the group and the others answer, one by one. Expect each in the call on the relay, hearing
    the three others (nobody dropped on membership, MC002 5), and c's row for d Joined, labelled Unverified (MC002 7)."""
    seeds, ips = lan(s, ["a", "b", "c", "d"])
    a, b, c, d = nodes = devices(s, ["a", "b", "c", "d"], seeds)
    introduce([(n, ips[n.name]) for n in nodes])
    for node in (a, b, d):
        node.group("g1", nodes, epoch=2)
    c.group("g1", [a, b, c], epoch=1)
    caller = {n.name: n for n in nodes}[caller_name]
    others = [n for n in nodes if n is not caller]
    placed = caller.call(*others, group_id="g1")
    s.expect("the group call is placed", placed.get("ok"), placed)
    call_id = placed.get("call_id")
    rang = until(others, lambda st: all(x.get("ringing") == call_id for x in st.values()), 20)
    for name, state in rang.items():
        s.expect(f"{name}: rings", state.get("ringing") == call_id, state)
    for node in others:
        node.accept()
    four = until(nodes, lambda st: all(in_call(x) and x.get("media_path") == "hop" and len(publishers(x)) >= 3
                                       for x in st.values()), 90)
    for name, state in four.items():
        s.expect(f"{name}: in the call on the relay", in_call(state) and state.get("media_path") == "hop", state)
        s.expect(f"{name}: the call did not end", call_row(state, call_id).get("state") == "Joined", state)
    steady(s, nodes, seconds=5, publishers=3)
    for node in nodes:
        st = node.state()
        joined = sorted(r.get("id") for r in st.get("roster", []) if r.get("state") == "Joined")
        if "roster" in st:  # an older node has no roster field
            s.expect(f"{node.name}: the three others joined", joined == sorted(n.account for n in nodes
                                                                             if n is not node), st)
        s.results[f"{node.name}_labels"] = {r.get("id"): r.get("membership") for r in st.get("roster", [])}
        if node is c and "roster" in st:
            label = [r.get("membership") for r in st["roster"] if r.get("id") == d.account]
            s.expect("c: d is labelled unverified, not dropped", label == ["unverified"], st)
    for node in nodes:
        node.leave()
    ended = until(nodes, lambda st: all(x.get("phase") == "Idle" for x in st.values()), 20)
    for name, state in ended.items():
        s.expect(f"{name}: idle after leaving", state.get("phase") == "Idle", state)
    s.results["call_id"] = call_id


def missed_add_member_calls(s):
    """C16 — one device missed an add (missed_add); a member both lists have calls the group."""
    missed_add(s, "a")


def missed_add_added_calls(s):
    """C17 — one device missed an add (missed_add); the one it missed calls. c's list does not have the caller, but
    the invite's copy of the list is newer than c's: c rings (MC002 3) and joins."""
    missed_add(s, "d")


def first_answer_of_one_who_missed_the_add(s):
    """C67 — C17's group (c missed that d was added), and only c answers d's call: the two are a pair. c's copy of the
    list does not have d. Expect both in the call, hearing each other."""
    seeds, ips = behind_nats(s, ["c", "d"], "cone", routed=True)
    c, d = nodes = devices(s, ["c", "d"], seeds)
    introduce([(n, ips[n.name]) for n in nodes])
    d.group("g1", [c, d], epoch=2)
    c.group("g1", [c], epoch=1)
    placed = d.call(c, group_id="g1")
    s.expect("the group call is placed", placed.get("ok"), placed)
    rang = until([c], lambda st: st["c"].get("ringing"), 20, step=0.05)
    s.expect("c rings", rang["c"].get("ringing") == placed.get("call_id"), rang["c"])
    c.accept()
    pair_goes_live(s, nodes, 90)
    steady(s, nodes)
    for node in nodes:
        node.leave()
    until(nodes, lambda st: all(x.get("phase") == "Idle" for x in st.values()), 20)


def answer_from_a_device_not_known_yet(s):
    """C68 — a group call in which one who declined is taken off the group while another still rings. The caller knows
    that other by their account alone (C60), and their accept comes 1.5 s late: their device is not known when it first
    dials. Expect both in the call, hearing each other."""
    seeds, ips = behind_nats(s, ["a", "b", "e"], "cone", routed=True)
    a, b, e = nodes = devices(s, ["a", "b", "e"], seeds)
    for one, other, by_account in ((a, b, True), (a, e, False), (b, a, False), (e, a, False)):
        known = one.contact(other, ips[other.name], by_account=by_account)
        s.expect(f"{one.name} knows {other.name}", known.get("ok"), known)
    for node in nodes:
        node.group("g1", nodes)
    a.late_accepts(1500)
    placed = a.call(b, e, group_id="g1")
    call_id = placed.get("call_id")
    s.expect("the group call is placed", placed.get("ok"), placed)
    rang = until([b, e], lambda st: all(x.get("ringing") for x in st.values()), 20, step=0.05)
    for name, state in rang.items():
        s.expect(f"{name} rings", state.get("ringing") == call_id, state)
    e.decline()
    said = until([a], lambda st: any(r.get("id") == e.account and r.get("state") == "Declined"
                                     for r in st["a"].get("roster", [])), 20, step=0.05)
    s.expect("a has e's answer", any(r.get("state") == "Declined" for r in said["a"].get("roster", [])), said["a"])
    a.group("g1", [a, b])
    b.accept()
    pair_goes_live(s, [a, b], 90)
    steady(s, [a, b])
    for node in (a, b):
        node.leave()
    until([a, b], lambda st: all(x.get("phase") == "Idle" for x in st.values()), 20)


def live_product(s):
    """C11 — a product without calls (live-products LP002): three devices on a LAN take the seat their link names on
    a serving node outside and signal inside the session. Expect each seated; a's data and its signal reach the two
    others, named as a's; b's signal for c is taken by c alone."""
    seeds, _ = lan(s, ["a", "b", "c"])
    a, b, c = live_devices(s, ["a", "b", "c"], seeds)
    live_session(s, [a, b, c], seeds[0])
    time.sleep(1)
    r = a.send_text("hello from a")
    s.expect("a sends data", r.get("ok"), r)
    r = a.signal("trouble")
    s.expect("a signals everyone", r.get("ok"), r)
    r = b.signal("caps", c)
    s.expect("b signals c", r.get("ok"), r)
    def arrived(st):
        return all(got(st[n], "data", a, "hello from a") and got(st[n], "signals", a, "seat_trouble")
                   for n in ("b", "c")) and got(st["c"], "signals", b, "caps")

    states = until([a, b, c], arrived, 15)
    for name in ("b", "c"):
        s.expect(f"{name}: a's data, as a's", got(states[name], "data", a, "hello from a") == 1, states[name])
        s.expect(f"{name}: a's signal, as a's", got(states[name], "signals", a, "seat_trouble") == 1, states[name])
    s.expect("c: b's signal for c", got(states["c"], "signals", b, "caps") == 1, states["c"])
    s.expect("a: not b's signal for c", got(states["a"], "signals", b, "caps") == 0, states["a"])
    s.expect("nothing refused", all(x.get("refused") == 0 for x in states.values()), states)
    s.results["taken"] = {n: st.get("taken") for n, st in states.items()}


def live_forgery(s):
    """C12 — the session's members behind their own symmetric NATs (the relay is the only way): b sends a signal on
    its own stream signed with a key not its own, as one holding the session's key could. Expect a and c to refuse it
    and take nothing from b."""
    seeds, _ = behind_nats(s, ["a", "b", "c"], "symmetric")
    a, b, c = live_devices(s, ["a", "b", "c"], seeds)
    live_session(s, [a, b, c], seeds[0])
    time.sleep(1)
    r = b.forge()
    s.expect("b forges", r.get("ok"), r)
    states = until([a, c], lambda st: all(x.get("refused", 0) >= 1 for x in st.values()), 15)
    for name, state in states.items():
        s.expect(f"{name}: the forgery refused", state.get("refused") == 1, state)
        s.expect(f"{name}: nothing from b", got(state, "signals", b, "caps") == 0, state)


def live_replay(s):
    """C13 — on a LAN: c sends one signed signal twice, byte for byte. Expect a and b to take the first and refuse
    the second."""
    seeds, _ = lan(s, ["a", "b", "c"])
    a, b, c = live_devices(s, ["a", "b", "c"], seeds)
    live_session(s, [a, b, c], seeds[0])
    time.sleep(1)
    r = c.replay()
    s.expect("c replays", r.get("ok"), r)
    # Both: the counts move on the session's I/O as the copies come, the signal reaches the product on its own thread
    # after (a state read between the two saw the replay refused and the first not yet taken).
    states = until([a, b], lambda st: all(x.get("refused", 0) >= 1 and got(x, "signals", c, "caps") >= 1
                                          for x in st.values()), 15)
    for name, state in states.items():
        s.expect(f"{name}: the first taken", got(state, "signals", c, "caps") == 1, state)
        s.expect(f"{name}: the replay refused", state.get("refused") == 1, state)


def live_join(s):
    """C14 — joining in band (live-products LP002): a and b on a LAN in the session their link names; c, whom it does
    not name, takes the seat later and asks with a note. Expect a and b to hear c ask once, with its note, and c to
    hear a and b ask; a admits c (and c, a): c's data reaches a; b refuses c: c is told, by b, and b takes nothing
    from c."""
    seeds, _ = lan(s, ["a", "b", "c"])
    a, b, c = live_devices(s, ["a", "b", "c"], seeds)
    live_session(s, [a, b], seeds[0])
    time.sleep(1)
    r = c.live("game:table-1", seeds[0], [], note="seat 3")
    s.expect("c: seated", r.get("ok"), r)
    states = until([a, b, c], lambda st: asked(st["a"], c) and asked(st["b"], c)
                   and asked(st["c"], a) and asked(st["c"], b), 20)
    for name in ("a", "b"):
        s.expect(f"{name}: c asked once, with its note", asked(states[name], c) == ["seat 3"], states[name])
    s.expect("c: a and b asked", asked(states["c"], a) == [""] and asked(states["c"], b) == [""], states["c"])
    s.expect("a and b: not each other", not asked(states["a"], b) and not asked(states["b"], a), states)
    for one, other in ((a, c), (c, a)):
        r = one.admit(other)
        s.expect(f"{one.name} admits {other.name}", r.get("ok"), r)
    r = b.refuse(c, "the table is full")
    s.expect("b refuses c", r.get("ok"), r)
    time.sleep(1)
    r = c.send_text("hello from c")
    s.expect("c sends data", r.get("ok"), r)

    def arrived(st):
        return got(st["a"], "data", c, "hello from c") and st["c"].get("refused_by")

    states = until([a, b, c], arrived, 15)
    s.expect("a: c's data, as c's", got(states["a"], "data", c, "hello from c") == 1, states["a"])
    s.expect("b: nothing from c", got(states["b"], "data", c, "hello from c") == 0, states["b"])
    s.expect("c: refused by b", [(x.get("from"), x.get("reason")) for x in states["c"].get("refused_by", [])]
             == [(b.account, "the table is full")], states["c"])
    s.expect("no one held", all(x.get("joiners") == 0 for x in (states["a"], states["b"])), states)


def live_own_relay(s):
    """C15 — a host whose mesh serves (circuit and media relay) names its own relay as the link's seat, as a match on
    a LAN with no relay of its own: it seats on it locally, and b and c, whom the link does not name, seat on it
    through it and ask. Expect a to hear b and c ask and b and c each other; all admitted, a's data reaches b and c,
    and b's reaches a and c."""
    seeds, ips = lan(s, ["a", "b", "c"], relays=0)
    a = s.node("a", "a", "--live", "--serve")
    seat = s.addr(a, ips["a"])
    b, c = live_devices(s, ["b", "c"], [seat])
    r = a.live("game:table-1", seat, [])
    s.expect("a: seated on its own relay", r.get("ok"), r)
    for node in (b, c):
        r = node.live("game:table-1", seat, [a], note=node.name)
        s.expect(f"{node.name}: seated on a's relay", r.get("ok"), r)
    states = until([a, b, c], lambda st: asked(st["a"], b) and asked(st["a"], c)
                   and asked(st["b"], c) and asked(st["c"], b), 20)
    s.expect("a: b and c asked", asked(states["a"], b) == ["b"] and asked(states["a"], c) == ["c"], states["a"])
    s.expect("b and c: each other asked", asked(states["b"], c) == ["c"] and asked(states["c"], b) == ["b"], states)
    for one, others in ((a, (b, c)), (b, (a, c)), (c, (a, b))):
        for other in others:
            if asked(states[one.name], other):
                r = one.admit(other)
                s.expect(f"{one.name} admits {other.name}", r.get("ok"), r)
    time.sleep(1)
    r = a.send_text("hello from a")
    s.expect("a sends data", r.get("ok"), r)
    r = b.send_text("hello from b")
    s.expect("b sends data", r.get("ok"), r)

    def arrived(st):
        return (got(st["b"], "data", a, "hello from a") and got(st["c"], "data", a, "hello from a")
                and got(st["a"], "data", b, "hello from b") and got(st["c"], "data", b, "hello from b"))

    states = until([a, b, c], arrived, 15)
    for name in ("b", "c"):
        s.expect(f"{name}: a's data, as a's", got(states[name], "data", a, "hello from a") == 1, states[name])
    for name in ("a", "c"):
        s.expect(f"{name}: b's data, as b's", got(states[name], "data", b, "hello from b") == 1, states[name])
    # Not "nothing refused": what a newcomer sends before it is admitted, its ask aside, is refused (as in C14).
    s.expect("no one held", all(x.get("joiners") == 0 for x in states.values()), states)


# --- The OS's events (audio-resilience ar4, B5) -------------------------------------------------------------------


def says_so(state):
    """I2's read-out: the engine says this device's audio cannot go (the OS has the session, the mic is missing or
    gives nothing)."""
    says = state.get("media", {}).get("says", {})
    return bool(says.get("os_has_session") or not says.get("capture_available", True) or says.get("capture_lost") or
                says.get("mic_missing_ms", 0) > 0 or says.get("mic_silent_ms", 0) > 0)


def expect_fresh(s, node, within=3):
    """I3: after a hang-up `node`'s cross-call ledger is a fresh process's (`audio_state`), within `within` s."""
    end = time.monotonic() + within
    ledger = node.audio_state()
    while not ledger.get("fresh") and time.monotonic() < end:
        time.sleep(0.25)
        ledger = node.audio_state()
    s.expect(f"{node.name}: a clean slate after the hang-up (I3)", ledger.get("fresh"), ledger)


def expect_honest(s, node):
    """I2: within its budget `node`'s engine says its audio cannot go."""
    states = until([node], lambda st: says_so(st[node.name]), HONEST_S)
    s.expect(f"{node.name}: the engine says the audio is taken (I2)", says_so(states[node.name]),
             states[node.name].get("media", {}))


def redial(s, caller, callee, call_id):
    """M7: the call ends and `caller` calls again: both hear each other (I1 at the redial), and neither keeps anything
    from the call before (I3)."""
    hang_up(s, caller, callee, call_id)
    for node in (caller, callee):
        expect_fresh(s, node)
    call_id, _ = place_and_answer(s, caller, callee)
    steady(s, [caller, callee], seconds=3)
    hang_up(s, caller, callee, call_id)
    for node in (caller, callee):
        expect_fresh(s, node)


def taken_without_ended(s):
    """C18 — 2026-11-19 (audio-resilience README § Why) on the lab's network: two devices on a LAN, emulated iPhones
    under that day's rules (a take's "ended" never comes, nothing on the return; the mic works in the background). In a
    call both hear each other; a goes to the background and another app's video takes its audio (a's engine says so:
    I2), the video stops with no "ended", a comes back: both hear each other again within I1's budget; then the redial
    (M7) is heard both ways and leaves a clean slate (I3)."""
    seeds, ips = lan(s, ["a", "b"])
    a, b = devices(s, ["a", "b"], seeds, phone="ios", rules="end:never,return:nothing,mic:works")
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, _ = place_and_answer(s, a, b)
    steady(s, [a, b], seconds=3)
    a.os_event("background")
    taken = a.os_event("other_app_audio", "start")
    s.expect("a: the other app takes the audio", taken.get("taken"), taken)
    expect_honest(s, a)
    time.sleep(2)
    a.os_event("other_app_audio", "stop", "no_end")
    a.os_event("foreground")
    expect_heard(s, [a, b], within=RECOVER_S + 1)  # the hearing check's hold (0.6 s) on top
    s.results["ledger_in_call"] = a.audio_state()
    redial(s, a, b, call_id)


def session_rewritten(s):
    """C19 — D8 × M3: someone else in a's process rewrites its live call's session (to playback, to the speaker,
    deactivated; R10). Each time both hear each other again within I1's budget, and a redial after it is heard both ways
    with a clean slate."""
    seeds, ips = lan(s, ["a", "b"])
    a, b = devices(s, ["a", "b"], seeds, phone="ios")
    introduce([(a, ips["a"]), (b, ips["b"])])
    for kind in ("playback", "speaker", "deactivated"):
        call_id, _ = place_and_answer(s, a, b)
        steady(s, [a, b], seconds=2)
        a.os_event("rewrite_session", kind)
        time.sleep(1)
        expect_heard(s, [a, b], within=RECOVER_S + 1)
        redial(s, a, b, call_id)


def os_events_in_a_call(s):
    """C20 — the OS's other events during a live call on an emulated iPhone (B5): a headset and Bluetooth come and go,
    the speaker, media services reset, inactive and back, the assistant, a phone call over ours, and a suspend of the
    whole process (SIGSTOP 3 s, SIGCONT). After each, both hear each other within I1's budget; the hang-up leaves a
    clean slate."""
    seeds, ips = lan(s, ["a", "b"])
    a, b = devices(s, ["a", "b"], seeds, phone="ios")
    introduce([(a, ips["a"]), (b, ips["b"])])
    call_id, _ = place_and_answer(s, a, b)
    steady(s, [a, b], seconds=2)
    events = [
        [("route", "wired_on")], [("route", "wired_off")], [("route", "bt_on")], [("route", "bt_off")],
        [("route", "speaker")], [("route", "earpiece")], [("media_reset",)], [("inactive",), ("foreground",)],
        [("assistant", "start"), ("assistant", "end")], [("os_call", "start"), ("os_call", "end")],
    ]
    for steps in events:
        for step in steps:
            answer = a.os_event(*step)
            s.expect(f"a: {' '.join(step)}", answer.get("ok"), answer)
            time.sleep(1)
        expect_heard(s, [a, b], within=RECOVER_S + 1)
    a.suspend()
    time.sleep(3)
    a.resume()
    expect_heard(s, [a, b], within=RECOVER_S + 1)
    states = {x.name: x.state() for x in (a, b)}
    s.expect("a and b: still in the call after the suspend", all(in_call(x) for x in states.values()), states)
    hang_up(s, a, b, call_id)
    for node in (a, b):
        expect_fresh(s, node)


SCENARIOS = {
    "C1": lan_call,
    "C2": relayed_call,
    "C3": punched_call,
    "C4": link_lost_and_mended,
    "C5": link_lost_for_good,
    "C6": calling_each_other,
    "C7": two_then_three,
    "C8": owner_dies_with_relay,
    "C9": last_one_stays,
    "C10": two_answer_at_once,
    "C11": live_product,
    "C12": live_forgery,
    "C13": live_replay,
    "C14": live_join,
    "C15": live_own_relay,
    "C16": missed_add_member_calls,
    "C17": missed_add_added_calls,
    "C18": taken_without_ended,
    "C19": session_rewritten,
    "C20": os_events_in_a_call,
    "C21": relayed_call_goes_direct,
    "C22": network_moved,
    "C23": network_moved_to_mobile_data,
    "C24": network_moved_at_the_called,
    "C25": group_member_moves,
    "C26": group_owner_moves,
    "C27": peer_gone_behind_nats,
    "C28": network_moved_to_a_public_peer,
    "C29": direct_link_opens_late,
    "C30": direct_again_after_a_reconnect,
    "C31": direct_again_past_a_router_that_remembers,
    "C32": direct_again_for_the_called,
    "C33": relay_refuses_the_reconnect,
    "C34": direct_link_opens_last_on_mobile_data,
    "C36": direct_link_opens_last,
    "C37": roster_overtakes_the_accept,
    "C38": room_without_internet,
    "C39": room_with_a_guest_who_does_not_know_the_node,
    "C40": room_before_any_relay_was_missed,
    "C41": room_with_relays_that_are_gone,
    "C42": room_whose_gone_relays_were_missed,
    "C43": group_moves_to_a_relay_in_the_room,
    "C44": group_moves_past_a_guest_who_does_not_know_the_relay,
    "C45": own_node_in_the_room,
    "C46": own_node_a_guest_does_not_know,
    "C47": own_node_past_relays_that_are_gone,
    "C48": own_node_after_a_long_ring,
    "C49": own_node_and_relays_missed_before,
    "C50": own_node_on_the_internet,
    "C51": own_node_alone_on_the_internet,
    "C52": own_node_the_second_does_not_know,
    "C53": own_node_with_two_addresses,
    "C54": own_node_with_two_addresses_not_parked,
    "C55": own_node_on_the_callers_computer,
    "C56": own_node_nobody_has_a_link_to,
    "C57": own_node_nobody_has_a_link_to_after_a_long_ring,
    "C58": own_node_that_answers_no_guest,
    "C59": own_node_that_never_answers_a_guest,
    "C60": call_by_account_alone,
    "C61": own_node_at_a_hostname,
    "C62": own_node_a_guest_asks_late,
    "C63": own_node_that_never_answers_a_guest_who_asks_late,
    "C64": lambda s: one_gone_while_connecting(s, "hangs up"),
    "C65": lambda s: one_gone_while_connecting(s, "unheard"),
    "C66": lambda s: one_gone_while_connecting(s, "dies"),
    "C67": first_answer_of_one_who_missed_the_add,
    "C68": answer_from_a_device_not_known_yet,
    "C69": lambda s: one_gone_while_connecting(s, "unheard", who="b"),
}

# Run again between versions (CL004): which devices take the older build, each way round.
VERSIONS = {
    "C1": [{"a": "old"}, {"b": "old"}],
    "C7": [{"b": "old"}, {"a": "old", "c": "old"}],
    "C9": [{"b": "old"}, {"c": "old"}],
    "C10": [{"b": "old"}, {"a": "old"}],
    "C16": [{"c": "old"}, {"d": "old"}],
    "C21": [{"a": "old"}, {"b": "old"}],
    "C22": [{"a": "old"}, {"b": "old"}],
    "C25": [{"c": "old"}, {"a": "old", "b": "old"}],
    "C26": [{"a": "old"}, {"b": "old", "c": "old"}],
    "C30": [{"a": "old"}, {"b": "old"}],
    "C32": [{"a": "old"}, {"b": "old"}],
    "C38": [{"a": "old"}, {"b": "old", "c": "old"}],
    "C45": [{"b": "old", "c": "old"}],
    "C46": [{"c": "old"}],
    "C52": [{"b": "old"}],
    "C47": [{"b": "old", "c": "old"}],
    "C50": [{"b": "old", "c": "old"}],
    "C60": [{"a": "old"}, {"b": "old"}],
    "C61": [{"a": "old", "b": "old"}, {"c": "old"}],
    "C64": [{"a": "old"}, {"b": "old"}],
    "C67": [{"d": "old"}, {"c": "old"}],
    "C68": [{"a": "old"}, {"b": "old"}],
    "C69": [{"a": "old"}, {"b": "old"}],
}


class RealtimeScenario(Scenario):
    """A scenario whose devices may run an older build (`versions`: node name → "old")."""

    def __init__(self, name, binary, out, node_class, old_binary=None, versions=None):
        super().__init__(name, binary, out, node_class)
        self.old_binary = old_binary
        self.versions = versions or {}

    def node(self, name, ns, *args):
        if self.versions.get(name) == "old":
            binary, self.binary = self.binary, self.old_binary
            try:
                return super().node(name, ns, *args)
            finally:
                self.binary = binary
        return super().node(name, ns, *args)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--node", required=True)
    parser.add_argument("--old-node", help="an older build's node: run the VERSIONS scenarios with it too")
    parser.add_argument("--out", required=True)
    parser.add_argument("--repeat", type=int, default=1, help="run each scenario this many times; every run must pass")
    parser.add_argument("scenarios", nargs="*")
    args = parser.parse_args()
    names = args.scenarios or list(SCENARIOS)
    runs = []
    for name in names:
        base = name.split("@")[0]
        if base not in SCENARIOS:
            print(f"unknown scenario {name}", flush=True)
            return 2
        for i in range(args.repeat):
            runs.append((name if args.repeat == 1 else f"{name}#{i + 1}", base, None))
        if args.old_node:
            for v, versions in enumerate(VERSIONS.get(base, [])):
                for i in range(args.repeat):
                    tag = f"{base}@v{v + 1}" + ("" if args.repeat == 1 else f"#{i + 1}")
                    runs.append((tag, base, versions))
    summary = {}
    for run_name, base, versions in runs:
        s = RealtimeScenario(run_name.replace("#", "-").replace("@", "-"), args.node, args.out, RealtimeNode,
                          old_binary=args.old_node, versions=versions)
        began = time.monotonic()
        try:
            SCENARIOS[base](s)
        except Exception:  # a scenario that breaks is a failure, with its trace
            s.failures.append(traceback.format_exc().strip().splitlines()[-1])
        finally:
            s.close()
        summary[run_name] = {
            "ok": not s.failures,
            "seconds": round(time.monotonic() - began, 1),
            "versions": versions or {},
            "failures": s.failures,
            "results": s.results,
        }
        print(f"{run_name}: {'ok' if not s.failures else 'FAILED'} ({summary[run_name]['seconds']} s)", flush=True)
        for failure in s.failures:
            print(f"  {failure}", flush=True)
    with open(os.path.join(args.out, "summary.json"), "w") as f:
        json.dump(summary, f, indent=2, default=str)
    # The container runs as root: what it wrote goes to whoever owns the output folder.
    owner = os.stat(args.out)
    sh(f"chown -R {owner.st_uid}:{owner.st_gid} {args.out}")
    return 0 if all(r["ok"] for r in summary.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
