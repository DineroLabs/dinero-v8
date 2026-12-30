# Public RPC guard

The DineroDPI phone and Mac apps read balances and hand in signed payments
through a few public hosts. On those hosts nginx handles TLS and a first rate
limit, then forwards JSON-RPC to this guard on `127.0.0.1:20990`. The guard is
the only process on the public path with the node's RPC login.

**What is public.** Only the methods in `ALLOWED`. They read the chain and the
waiting payments, or hand in a payment that is already signed. Everything else
is refused, including methods added to the node later. Names are compared
exactly, and one refused call refuses its whole batch.

**`wallet.snapshot`** must name 1 to 100 addresses. The guard rebuilds its
parameters and passes on only the fields it knows.

**Signed payments** sent with `sendrawtransaction` go to the node's
`mempool.sendrawtransaction`. That call looks at the payment alone and has
nothing to do with a wallet on the host.

**Pacing.** A client that asks fast waits for its turn, up to five seconds, and
then gets HTTP 429. The guard also paces all clients together so that the node
is not overloaded. Searches have a limit of their own.

| Setting | Default | Meaning |
|---|---|---|
| `RPC_AUTH` | required | `user:password` of the node, from a file only root can read |
| `GUARD_PORT` | 20990 | port the guard listens on |
| `UPSTREAM_HOST`, `UPSTREAM_PORT` | 127.0.0.1, 20998 | the node |
| `CLIENT_PER_SECOND` | 20 | requests per second for one client |
| `NODE_PER_SECOND` | 40 | requests per second for the node |
| `SEARCHES_PER_MINUTE` | 600 | searches per minute for one client |

nginx must pass the client's address in `X-Real-IP` and use a
`proxy_read_timeout` of 50 seconds.

## Tests

```sh
python3 -m unittest discover -s ops/rpc-guard -p 'test_*.py' -v
```

They use a stand-in for the node and take about 20 seconds.

## Replacing the guard on a host

1. Keep a copy of the running script and its settings.
2. Replace one host at a time and compare the script's SHA-256.
3. Check a balance and a signed payment from a phone, and that an unknown and a
   privileged method are refused.
4. Watch the 403 and 429 answers and the node before moving to the next host.

Add a method only after checking what it reads, and add a test for it.
