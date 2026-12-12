"""Release every test process and temporary wallet, preserving the first failure."""
from functools import partial
import shutil
import sys

def finish(actions):
    primary = sys.exc_info()[1]
    failures = []
    for action in actions:
        try:
            action()
        except Exception as error:
            failures.append(error)
    if not failures:
        return
    cause = primary if primary is not None else failures.pop(0)
    for error in failures:
        detail = f"Wallet cleanup: {type(error).__name__}: {error}"
        if hasattr(cause, "add_note"):
            cause.add_note(detail)
        else:
            print(detail, file=sys.stderr)
    if primary is None:
        raise cause

def stop_node(node):
    process = node.process
    if process is None:
        return
    try:
        if process.poll() is None:
            node.stop()
    finally:
        if process.poll() is None:
            process.kill()
        process.wait()

def clean_wallets(nodes, device=None, work=None):
    actions = [device.close] if device else []
    for node in nodes:
        if node is not None:
            actions.extend((partial(stop_node, node), partial(shutil.rmtree, node.root)))
    if work is not None:
        actions.append(partial(shutil.rmtree, work))
    finish(actions)
