# Troubleshooting

## Database Locked or Data Directory in Use

1. Confirm the exact node, network, data directory, and version in use. Check
   the startup log and the service manager for another process using that
   directory, including a daemon launched by the desktop wallet. Do not start a
   second instance against it.
2. If the process is yours and should stop, close the desktop wallet normally,
   stop the exact service or container that launched the daemon, or use Ctrl+C
   in the daemon's foreground terminal. Wait for the target process to exit;
   a short sleep or an RPC timeout does not confirm shutdown.
3. With the daemon stopped, check disk space, directory ownership and
   permissions, and logs for storage errors. Preserve a verified offline backup
   of the wallet data (including recovery copies) and configuration before any
   repair. Do not delete lock files, databases, or wallet directories.
4. If nothing is using the directory and there is no unresolved storage error,
   restart one instance with the same data directory and network. Check logs,
   active height and hash, and wallet availability. If the lock recurs, leave
   the files intact and collect the exact error and release version before
   following a documented recovery procedure. Redact private paths, credentials,
   and recovery words from diagnostics you share.

## Wallet or Node Shows an Old Height

Capture:

- release version
- current height
- best hash
- peer count
- startup command line
- recent logs around peer connection and block download

## Mobile Local Validation Does Not Advance

Capture:

- local validated height
- best header height
- bridge peer count
- `getdata` lines
- `utxoblk` receive lines
- `ConnectTip` or validation lines
- snapshot/bootstrap restore lines

## SV2 Mining Connects But Does Not Mine

Capture:

- pool endpoint
- pinned server public key
- selected backend
- miner binary path
- `link connected` / channel open / job received lines
- share accepted/rejected lines

## Disk Space Problems

Operator nodes and archival bridge nodes need disk headroom. If a node is close to full, do not wait for it to fail silently. Move the role to a larger host or prune only if that node is not expected to serve historical data.
