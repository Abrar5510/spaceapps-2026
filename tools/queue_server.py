"""Player queue for the live stream at play.marswalk.earth.

The Cloudflare tunnel sends / and /queue/* here; everything else goes to the signalling server.
Visitors get tools/queue.html, which joins the line and polls /queue/status every 2 s.
tools/serve.sh runs several game copies (streamer ids slot0, slot1, ...); each visitor gets a free one
(the page embeds /player.html?StreamerId=slotN), so that many people play at once. When all copies are
taken, newcomers wait; when a player leaves, stops polling, or runs out of time while others wait,
the next visitor gets that copy and its mission is reset.

    python3 tools/queue_server.py --slots 2  # serves on 127.0.0.1:8099 (started by tools/serve.sh)
    python3 tools/queue_server.py --test     # self-check of the queue logic, no network
"""
import json
import os
import sys
import threading
import time
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

PORT = 8099
TURN_SECONDS = 10 * 60   # a turn is cut short only when someone is waiting
GRACE_SECONDS = 2 * 60   # warning a solo player gets when someone joins after their time is up
STALE_SECONDS = 15      # a visitor who stops polling this long loses their place
PAGE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "queue.html")


class Queue:
    def __init__(self, slots=1, on_new_player=lambda slot: None, clock=time.monotonic):
        self.line = []                 # ticket ids in arrival order, players and waiters alike
        self.seen = {}                 # id -> last poll time
        self.slot = {}                 # id -> game copy (0..slots-1) for everyone playing
        self.started = {}              # id -> when their turn began
        self.slots = slots
        self.lock = threading.Lock()
        self.on_new_player = on_new_player
        self.clock = clock

    def _waiting(self):
        return [t for t in self.line if t not in self.slot]

    def join(self):
        with self.lock:
            tid = uuid.uuid4().hex
            now = self.clock()
            self.line.append(tid)
            self.seen[tid] = now
            if self._waiting() == [tid] and len(self.slot) == self.slots:
                for t in self.slot:  # first person waiting: long solo turns still get GRACE_SECONDS warning
                    self.started[t] = max(self.started[t], now - TURN_SECONDS + GRACE_SECONDS)
            self._settle()
            return tid

    def leave(self, tid):
        with self.lock:
            self._drop(tid)
            self._settle()

    def status(self, tid):
        """pos 0 = your turn (slot = which game copy), n = n people ahead of you, -1 = not in line."""
        with self.lock:
            if tid in self.seen:
                self.seen[tid] = self.clock()
            self._settle()
            if tid not in self.seen:
                return {"pos": -1}
            waiting = self._waiting()
            if tid in self.slot:
                left = max(0, int(TURN_SECONDS - (self.clock() - self.started[tid]))) if waiting else None
                return {"pos": 0, "slot": self.slot[tid], "waiting": len(waiting), "turn_left": left,
                        "turn_seconds": TURN_SECONDS}
            return {"pos": waiting.index(tid) + 1, "waiting": len(waiting), "turn_left": None,
                    "turn_seconds": TURN_SECONDS}

    def _drop(self, tid):
        if tid in self.seen:
            self.line.remove(tid)
            del self.seen[tid]
            self.slot.pop(tid, None)
            self.started.pop(tid, None)

    def _settle(self):
        now = self.clock()
        for tid in [t for t in self.line if now - self.seen[t] > STALE_SECONDS]:
            self._drop(tid)
        expired = sorted((t for t in self.slot if now - self.started[t] > TURN_SECONDS), key=self.started.get)
        for tid in expired[:len(self._waiting())]:   # time is up and someone is waiting for a copy
            self._drop(tid)
        free = sorted(set(range(self.slots)) - set(self.slot.values()))
        for tid, slot in zip(self._waiting(), free):
            self.slot[tid], self.started[tid] = slot, now
            self.on_new_player(slot)


def reset_mission(slot):
    """Fresh mission for each player: hand R to their game copy (Marswalk/Source/Marswalk/MarswalkMission.cpp, PollJobs)."""
    try:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import ue
        d = ue.slot_jobs(slot)
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, "key.tmp"), "w") as f:
            f.write("R")
        os.replace(os.path.join(d, "key.tmp"), os.path.join(d, "key"))  # atomic: the game never reads half a key
    except OSError as e:  # never take the server down
        print("mission reset failed:", e, file=sys.stderr)


QUEUE = None  # built in __main__ once --slots is known


class Handler(BaseHTTPRequestHandler):
    def _send(self, code, body, ctype="application/json"):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def _tid(self):
        return parse_qs(urlparse(self.path).query).get("id", [""])[0]

    def do_GET(self):
        path = urlparse(self.path).path
        if path == "/":
            with open(PAGE, "rb") as f:
                self._send(200, f.read(), "text/html; charset=utf-8")
        elif path == "/queue/status":
            self._send(200, QUEUE.status(self._tid()))
        else:
            self._send(404, {"error": "not found"})

    def do_POST(self):
        path = urlparse(self.path).path
        if path == "/queue/join":
            self._send(200, {"id": QUEUE.join()})
        elif path == "/queue/leave":
            QUEUE.leave(self._tid())
            self._send(200, {"ok": True})
        else:
            self._send(404, {"error": "not found"})

    def log_message(self, *args):
        pass  # polling every 2 s would flood the log


def _test():
    t = [0.0]
    resets = []
    q = Queue(on_new_player=resets.append, clock=lambda: t[0])
    a, b, c = q.join(), q.join(), q.join()
    assert [q.status(x)["pos"] for x in (a, b, c)] == [0, 1, 2] and resets == [0]
    q.leave(a)                                   # player leaves: next is up, mission reset
    assert q.status(b)["pos"] == 0 and q.status(c)["pos"] == 1 and len(resets) == 2
    t[0] += STALE_SECONDS + 1
    q.status(b)                                  # c stopped polling: dropped, b keeps playing
    assert q.status(c)["pos"] == -1 and q.status(b)["pos"] == 0 and q.status(b)["turn_left"] is None
    t[0] += TURN_SECONDS + 1                     # alone: no time limit
    assert q.status(b)["pos"] == 0
    d = q.join()
    assert q.status(d)["pos"] == 1 and q.status(b)["turn_left"] == GRACE_SECONDS  # b is warned, not cut off
    for _ in range(GRACE_SECONDS // 10):         # both keep polling through the warning
        t[0] += 10
        assert q.status(b)["pos"] == 0 and q.status(d)["pos"] == 1
    t[0] += 1                                    # time is up while someone waits: d's turn
    assert q.status(d)["pos"] == 0 and q.status(b)["pos"] == -1 and len(resets) == 3

    # three game copies: three people play at once, each on their own copy; the fourth waits
    t[0], resets = 0.0, []
    q = Queue(slots=3, on_new_player=resets.append, clock=lambda: t[0])
    p = [q.join() for _ in range(4)]
    st = [q.status(x) for x in p]
    assert [s["pos"] for s in st] == [0, 0, 0, 1] and sorted(resets) == [0, 1, 2]
    assert st[0]["turn_left"] == TURN_SECONDS    # someone waits, so turns are timed
    q.leave(p[1])                                # p1's copy goes to the waiter, mission reset there
    assert q.status(p[3])["slot"] == st[1]["slot"] and resets[-1] == st[1]["slot"]
    assert q.status(p[0])["turn_left"] is None   # nobody waiting any more
    print("queue self-check ok")


if __name__ == "__main__":
    if "--test" in sys.argv:
        _test()
    else:
        slots = int(sys.argv[sys.argv.index("--slots") + 1]) if "--slots" in sys.argv else 1
        QUEUE = Queue(slots, on_new_player=reset_mission)
        print(f"queue on http://127.0.0.1:{PORT}, {slots} game copies")
        ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
