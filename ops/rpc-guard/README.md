# Public RPC bridge guard

The public seed host uses nginx for TLS, Basic Auth and rate limiting. Nginx
forwards JSON-RPC to the loopback guard on port 20990. The guard is the only
public-path process with the daemon RPC credential and forwards only the
methods in `ALLOWED_METHODS`. A new daemon method is unavailable until reviewed
and explicitly added here.

The guard closes each client connection after one request, limits active
workers to 32, and returns HTTP 503 with `Retry-After: 1` when saturated.
The nginx rate limit remains the first defense against abusive request rates.

`wallet.snapshot` has a second condition: every request must name at least one
address. Without that condition the daemon would read its own loaded wallet,
including its address and transaction history. `sendrawtransaction` is allowed
solely so mobile wallets can broadcast an already signed transaction; all
wallet creation, signing, key export and admin methods are denied.

Run the local tests with:

```sh
python3 -m unittest discover -s ops/rpc-guard -p 'test_*.py' -v
```

Before replacing a live guard, compare the last day's logged method names on
SJ, NA and EU1 with this list. The 2026-12-01 sample contained `initialize`,
`logs.recent`, unscoped wallet methods and other calls this guard will reject.
Determine whether any owner monitoring uses those calls, then move it to a
host-local authenticated RPC channel. Do not silently widen the public list.

Deploy one bridge at a time with a backup of its current script and service
configuration. Confirm the running script hash, successful phone balance and
header reads, a scoped `wallet.snapshot`, transaction broadcast through a safe
test transaction, and denial of an unknown and a privileged method. Observe
HTTP 403/429 rates and node health before proceeding to the next bridge.
The Light v2 methods will answer only after the final Core binary that
implements them has been installed.
