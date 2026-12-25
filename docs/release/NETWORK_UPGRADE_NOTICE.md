# Network upgrade notice (`network-upgrade.json`)

Published as an asset on every GitHub release that changes consensus or P2P
compatibility. Wallets fetch it from
`https://github.com/DineroLabs/dinero-v8/releases/latest/download/network-upgrade.json`.
An absent asset (HTTP 404) means "no mandatory upgrade pending".

```json
{
  "schema": "dinero.network-upgrade.v1",
  "network": "mainnet",
  "profile": "compact-v1-60s-v1",
  "release": "8.2.0",
  "activation_height": 150000,
  "min_versions": { "dinero-qt": "8.2.0", "dinerod": "8.2.0", "dinerodpi": "1.4.0" },
  "message": "v8.2.0: 60-second blocks and the new private pool. Update before block 150000."
}
```

Rules:

- `activation_height` is a positive integer below 4294967295.
- Unknown fields are ignored. Any parse or schema error means "no notice".
- Versions are dotted integers; any suffix after the third number
  (for example `-metal-fix1`) is ignored for comparison.
- A client whose own key is missing from `min_versions` treats the notice as
  absent.
- The notice is advisory. Consensus is enforced by the node.

Publishing rule: wallets read the notice from the release GitHub marks as
"latest" (prereleases are skipped). Attach the current `network-upgrade.json`
to **every** normal release from the moment it is first published until a newer
notice replaces it, including hotfix releases such as `v8.2.0-windows1` if they
are published as normal releases. A release without the asset looks like "no
upgrade pending" to older wallets and silences their warning.

The height above is an example. Publish the real activation height only once
it is fixed in the release's chain parameters.

## v8.3.0: the Dinero shielded pool

`docs/release/network-upgrade.v8.3.0.json` is the notice for this upgrade. Its
height is the "no notice" value until the real height is fixed in the release's
chain parameters (`include/consensus/dinero_shielded_profile.h`).

1. Put the same height in both places.
2. Add `dinerodpi` with the first phone version that has the new pool. Without
   the key, phones show no notice.
3. Attach the file as `network-upgrade.json` to v8.3.0 and to every normal
   release after it. Choose the height so that it is at least three weeks away
   when v8.3.0 is published.

Every desktop wallet since v8.2.0 then shows "Update required" with a
countdown. An updated wallet counts down too, and its private page says what
will change. From the block before the switch, updated nodes refuse peers that
do not announce `NODE_DINERO_SHIELDED_V1`, with the reason
`upgrade-required: dinero-shielded-v1`.

Client behaviour is pinned by `qt/tests/vectors/network_upgrade_policy_v1.json`
(byte-identical copy in DineroDPI `DineroDPI/test-vectors/`).
