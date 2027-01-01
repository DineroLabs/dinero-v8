#!/usr/bin/env python3
"""A node that is asked to stop stops, also while it is still starting.

The desktop app starts dinerod with --stop-when-stdin-closes=1 and closes the
pipe when it quits. This starts the real dinerod (regtest) and closes that pipe
at every step of the start, in a brand-new data folder and in one with a chain
and a wallet, and later while the node runs. Every time the node has to end by
itself with exit code 0, and the next start has to find everything again. On
Linux and macOS the same is done with SIGTERM.

It also checks the "[Startup] ..." lines the app shows while it waits, and that
a start removes the work folders of a node that was killed, and nothing else.

Usage: test_start_stop.py DINEROD
"""
import base64, json, os, re, signal, socket, subprocess, sys, tempfile, time, urllib.request
from pathlib import Path

BLOCKS = 120
STEPS = ["opening", "blocks", "wallets", "network", "ready"]


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Node:
    def __init__(self, dinerod, folder):
        self.rpc, self.log = free_port(), folder.parent / (folder.name + ".log")
        with open(self.log, "wb") as log:
            self.proc = subprocess.Popen(
                [dinerod, "-regtest", "-daemon=0", "-server", "-rpcuser=t", "-rpcpassword=t",
                 f"-rpcport={self.rpc}", f"-port={free_port()}", f"-datadir={folder}", "-listenonion=0",
                 "-discover=0", "-dnsseed=0", "-fixedseeds=0", "--stop-when-stdin-closes=1"],
                stdin=subprocess.PIPE, stdout=log, stderr=subprocess.STDOUT)

    def text(self):
        return self.log.read_text(encoding="utf-8", errors="replace")

    def steps(self):
        lines = self.text().split("\n")[:-1]
        return [line.split()[1:] for line in lines if line.startswith("[Startup] ")]

    def wait_for(self, step):
        end = time.time() + 120
        while not any(s[0] == step for s in self.steps()):
            if self.proc.poll() is not None or time.time() > end:
                raise RuntimeError(f"no step '{step}', exit code {self.proc.poll()}:\n{self.text()[-1500:]}")
            time.sleep(0.002)

    def call(self, method, *params):
        body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": list(params)}).encode()
        request = urllib.request.Request(f"http://127.0.0.1:{self.rpc}/", data=body, headers={
            "content-type": "application/json", "authorization": "Basic " + base64.b64encode(b"t:t").decode()})
        reply = json.load(urllib.request.urlopen(request, timeout=180))
        if reply.get("error"):
            raise RuntimeError(f"{method}: {reply['error']}")
        return reply["result"]

    def close_pipe(self):
        self.proc.stdin.close()

    def signal(self):
        self.proc.send_signal(signal.SIGTERM)

    def ended(self, what):
        """Ends by itself with exit code 0. Returns whether the start was cut short."""
        try:
            code = self.proc.wait(timeout=60)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            raise RuntimeError(f"{what}: still running after 60 s\n{self.text()[-1500:]}") from None
        text = self.text()
        if code != 0 or "[FATAL]" in text or "[DaemonApp] ❌" in text:
            raise RuntimeError(f"{what}: exit code {code}\n{text[-1500:]}")
        return "[Shutdown] Stopped while starting" in text


def check(ok, what):
    print(("PASS " if ok else "FAIL ") + what, flush=True)
    if not ok:
        raise SystemExit(1)


def main():
    dinerod = str(Path(sys.argv[1]).resolve())
    root = Path(tempfile.mkdtemp(prefix="dinero-start-stop-"))
    asks = {"pipe": Node.close_pipe} | ({} if os.name == "nt" else {"signal": Node.signal})

    # A brand-new folder. Whatever moment is chosen, the next start works.
    cut = 0
    for how, ask in asks.items():
        for step in STEPS[:2]:
            folder = root / f"new-{how}-{step}"
            node = Node(dinerod, folder)
            node.wait_for(step)
            ask(node)
            cut += node.ended(f"new folder, {how} at '{step}'")
            node = Node(dinerod, folder)
            node.wait_for("ready")
            address = node.call("wallet.createhd", "w") and node.call("wallet.getnewaddress", "taproot", "m")
            address = address["address"] if isinstance(address, dict) else address
            node.call("generatetoaddress", 1, address)
            height = node.call("getblockcount")
            node.close_pipe()
            node.ended("new folder, second start")
            check(height == 1, f"new folder, {how} at '{step}': the next start works and mines")
    check(cut > 0, f"new folder: {cut} start(s) were cut short")

    # A folder with a chain and a wallet.
    folder = root / "chain"
    node = Node(dinerod, folder)
    node.wait_for("ready")
    node.call("wallet.createhd", "w")
    address = node.call("wallet.getnewaddress", "taproot", "m")
    address = address["address"] if isinstance(address, dict) else address
    node.call("generatetoaddress", BLOCKS, address)
    tip = node.call("getbestblockhash")
    node.close_pipe()
    check(not node.ended("running node"), "a running node stops when the pipe closes")

    # Work folders of a node that was killed, and three that are not such.
    left = [folder / ("dno-spool-" + "0" * 31 + "a"), folder / "blockchain" / ("dno-spool-" + "b" * 32)]
    kept = [folder / ("dno-spool-" + "c" * 32), folder / "dno-spool-mine", folder / ("spool-" + "d" * 32)]
    for path in left + kept:
        path.mkdir()
        (path / "records.sqlite").write_bytes(b"x")
    (kept[0] / "notes.txt").write_text("not a work folder")

    cut = 0
    for how, ask in asks.items():
        for step in STEPS:
            node = Node(dinerod, folder)
            node.wait_for(step)
            ask(node)
            short = node.ended(f"chain, {how} at '{step}'")
            cut += short
            took = re.search(r"phase=workers_joined elapsed_ms=(\d+)", node.text())
            print(f"  {how} at '{step}': ended with 0{', start cut short' if short else ''}"
                  f"{f', services stopped in {took[1]} ms' if took else ''}", flush=True)
            # Its workers have only just begun their pause of five seconds.
            if step == "ready":
                check(int(took[1]) < 6000, f"{how}: stopping does not wait for the pauses of the workers")
    check(cut >= 2 * len(asks), f"with a chain: {cut} of {len(asks) * len(STEPS)} starts were cut short")

    node = Node(dinerod, folder)
    node.wait_for("ready")
    names = [step[0] for step in node.steps()]
    order = [name for i, name in enumerate(names) if i == 0 or names[i - 1] != name]
    counts = [step[1] for step in node.steps() if step[0] == "blocks"]
    check(order[-5:] == STEPS, f"the start reports its steps in order: {order}")
    check(counts[0] == f"0/{BLOCKS}" and counts[-1] == f"{BLOCKS}/{BLOCKS}",
          f"the blocks are counted from the first to the last: {counts}")
    check(node.call("getbestblockhash") == tip and address in json.dumps(node.call("wallet.listaddresses")),
          "chain and wallet are the same after all of this")
    check(not any(path.exists() for path in left), "work folders of a killed node are gone")
    check(all((path / "records.sqlite").exists() for path in kept) and (kept[0] / "notes.txt").exists(),
          "folders that are not such work folders stay")
    text = node.text()
    check("Added block" not in text and "[SQL-PREP]" not in text, "the output has no line for every block or statement")
    node.close_pipe()
    node.ended("last stop")
    print("ALL START AND STOP CHECKS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
