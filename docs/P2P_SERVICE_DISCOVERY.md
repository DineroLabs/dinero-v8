# Discovering SV2 pools and swap watchtowers

A running Dinero node can learn service addresses from other Dinero peers. Its operator can also publish one pool and one watchtower. Each node makes its own choices. This feature changes no consensus rules, starts no miner or tower, and adds no port forwarding, DNS records or public RPC methods.

A fresh node still needs a first contact, such as a saved peer, a manually supplied peer or the existing network bootstrap mechanism. Discovery can continue across connected, upgraded peers during a seed outage. A disconnected installation with no contacts cannot find the network on its own.

## Choose services in the desktop wallet

### Automatic protection for DIN/BTC swaps

On a new desktop wallet, choose **Turn on swaps** from the Swap tab. Review the disclosure and restart Dinero. With no previous selection, the wallet offers N5 and DineroTX together. Enabling swaps saves their two public node IDs and HTTPS certificate key fingerprints. Each time the wallet contacts a tower it resolves the current address from signed peer listings. Neither tower needs a fixed IP or DNS entry in the wallet.

If swaps are already enabled with the original DineroTX service, finish open swaps, click **Use both watchtowers** on the Swap tab, confirm and restart Dinero. Existing custom choices stay in effect. To change them, use **Network → P2P pools and watchtowers → Use N5 and DineroTX**, review the keys and save. These settings apply to the wallet's managed daemon. Configure a separately managed daemon with the option below.

When buying DIN with BTC, both services receive the swap terms, addresses and pre-signed transactions. The wallet tries both. A fresh armed response for the exact package from either service allows funding once the other swap checks pass. If neither can confirm, the wallet holds the prepared BTC transaction. A signed listing, a stored copy and a health check each provide less assurance than an armed response.

**1 of 2 copies** means the wallet has a storage receipt from only one tower. Keep the wallet open and unlocked. It retries delivery to the missing recipient while the locks still need protection, including after a restart. It checks the original recipient's ID and key and the exact package hash before retrying. While just one tower holds the package, the other cannot act on it if the wallet and the first tower both go offline. Two copies also cannot guarantee that both towers stay online. Continue monitoring the swap until it finishes.

### Custom pools and watchtowers

1. Run a discovery-capable daemon. For swaps the daemon needs a build with `DINERO_SWAP_LIGHT_BTC=ON`. For mining, use the matching discovery-capable CPU or GPU SV2 miner.
2. Open **Network → P2P pools and watchtowers** and click **Refresh**. Allow time for a peer to send its listings.
3. Select a primary pool, an optional backup, and up to two swap watchtowers. Check each complete 40-character node ID and 64-character service key with its operator through an independently trusted channel. Anyone can create an identity and sign a listing.
4. Review the fee and service keys and confirm the choices. The displayed fee becomes the maximum **advertised** fee for that pool. A signed fee declaration cannot guarantee the operator's payouts, availability or actual fees.
5. For mining, select **Discovered · SV2** and start mining when ready. The miners resolve a numeric address each time they connect. An established authenticated session can continue while announcements are unavailable. The backup has its own payout history and share window.
6. For swaps, finish active swaps before changing towers. Restart the wallet and its managed daemon for the new choices to take effect. Enabling swaps is a separate action. Both selected towers can learn the swap terms, addresses and pre-signed transactions. Keep the wallet running during a swap.

A different service key or node identity needs new approval. Address changes with the same approved keys can be followed automatically. During discovery outages the miner waits for an approved listing and swap funding waits for a current armed response for the exact package. Choosing **DineroTX only (legacy HTTPS)** and clearing the second tower restores the previous service on restart. Selecting a manual or preset mining mode uses its existing connection settings.

## Publish from a full node

Run each service separately and verify it is reachable at the same public IP as the node. Put the appropriate entries in `dinero.conf` and restart the daemon. Replace the placeholders with lowercase hex. Publish only the roles you operate. No service IP or hostname goes into these settings.

```ini
p2p.service_discovery=1
p2p.pool_key=<32-byte-SV2-Noise-public-key-in-hex>
p2p.pool_port=4444
p2p.pool_fee_bps=100
p2p.tower_key=<SHA256-of-DER-encoded-HTTPS-SPKI-in-hex>
p2p.tower_port=443
```

The example declares a 1% fee. Set the actual pool fee in basis points and update the announcement when the fee changes. The daemon requires an explicit fee between 0 and 10000 for a pool. The service keys must be public. Never copy a private key, seed phrase, RPC credential or pool ops token into a listing.

Obtain the Noise public key from the running pool's key file and the tower's SPKI digest from its leaf certificate.

```sh
dinero-sv2-pool --print-pubkey --tp-key "$POOL_KEY_FILE"
openssl x509 -in "$TOWER_CERT" -noout -pubkey |
  openssl pkey -pubin -outform DER |
  openssl dgst -sha256 -binary | xxd -p -c 32
```

The tower must serve `/v1/packages` and `/v1/armed/<hash>` directly on HTTPS without redirects. Its certificate must chain to a trusted root and include the advertised IP in its subject alternative names. Renew that certificate for the new IP if the address changes. A certificate containing only a DNS name will fail. Keep the private node identity and service keys stable across restarts.

Peers must first verify the node's public P2P address by dialing back. This check does not establish service health. Publishing shares the public IP, service port, node ID and service key with the network. Operators behind NAT must independently arrange inbound reachability for the roles they choose to publish. Keep SSH, RPC, pool administration and internal tower endpoints private.

## Inspect or configure without the desktop wallet

Run `dinero-cli services.list` on your own node to see its current verified listings. Each entry includes `kind`, `node`, `key`, `endpoint`, `fee_bps`, `issued` and `expires`. Times are Unix seconds. The authenticated RPC lists public advertisements only. Local approvals remain private.

A mainnet SV2 miner can use its own daemon's `p2p-services-v1.json` with the following invocation. Omit the three backup options for one pool. The GPU miner accepts the same discovery options.

```sh
dinero-sv2-miner --address "$PAYOUT_ADDRESS" \
  --service-directory "$DATADIR/p2p-services-v1.json" \
  --pool-node "$PRIMARY_NODE" --server-pubkey "$PRIMARY_KEY" --max-pool-fee-bps 100 \
  --backup-pool-node "$BACKUP_NODE" --backup-server-pubkey "$BACKUP_KEY" \
  --backup-max-pool-fee-bps 150
```

For an already enabled swap client set `swap.tower_url` to one or two approved pairs with no spaces. Each pair contains a node ID and an HTTPS SPKI digest. Omit the second pair and comma for a single tower. Leave `swap.tower_inbox`, `swap.backup_tower_url` and `swap.backup_tower_pin` unset in this mode.

```ini
swap.tower_url=p2p:<node-id>:<spki-hex>,<second-node-id>:<second-spki-hex>
```

The wallet attempts delivery to every currently resolved approved tower. A storage receipt alone cannot authorize funding. One fresh armed response for that package is sufficient. Two distinct operators and service keys are required for two selections. A service operator can lie, so check operator independence separately.

### Manually configured HTTPS towers

For fixed addresses, use an HTTPS URL in `swap.tower_url` and a different HTTPS URL in `swap.backup_tower_url`. Set `swap.backup_tower_pin` to the backup service's independently verified public key pin in `sha256//<base64>` format. Both services receive the swap package.

When only one tower stores a package, the wallet records which delivery is missing and retries just that delivery while the swap is active, including after a restart. The retry stays bound to the configured URL and, for the backup, the original pin. Finish active swaps before changing these settings.

## Verify wallet failover on regtest

With Bitcoin Core tools on the path and wallet tests enabled, build the test programs and run the following from the source root. Replace `build` with the build directory.

```sh
cmake --build build --target swap_e2e_fixture_daemon swap_e2e_tool dinero-swap-tower dinero-swap-tower-intake test_swap_runner test_swap_tower_http
ctest --test-dir build --output-on-failure -R '^(SwapRunner|SwapTowerHttp|SwapTowerFailover_first|SwapTowerFailover_second)$'
```

The two failover cases run two watchers and two local HTTP intakes. They use independent signed test listings and route the approved services to loopback. Both watchers must acknowledge identical packages on disk. The test stops one watcher and its intake before allowing the wallet to read any acknowledgments. The remaining tower must confirm the package and settle the swap after the buyer goes offline. Each run starts fresh regtest chains and checks payout balances. The runner tests also cover an outage before delivery, stale confirmations and recovery across a wallet restart.

## Protocol and limitations

- Discovery and relay are enabled by default. Set `p2p.service_discovery=0` and remove publication keys to opt out. Older peers can continue normal block relay.
- After identity and release handshakes, peers with `NODE_SERVICE_ADS` (bit 36) can exchange `svcann` v1. A signature covers the network magic, kind, issuance and expiry times, node public key, public IPv4 or IPv6 address, port, fee and service key. Forwarders verify and relay the original packet, preserving its expiry.
- The node signs approximately every five minutes, or after a verified address change. Listings expire after 15 minutes with 30 seconds of allowed future clock skew. Keep clocks synchronized. A stopped publisher may remain visible until expiry.
- The directory holds up to 256 listings with space reserved for two local roles. A newer record replaces the prior one for the same signer and kind. Verification is rate limited per peer and globally. Gossip runs in bounded batches. A listing can be delayed, crowded out or withheld.
- The daemon writes an atomic snapshot in its own data directory, owner-only on POSIX. The miner trusts the local daemon to verify signatures. Never use a downloaded snapshot or data directory writable by another user. The miner checks the network, time, public socket, approved operator, declared fee and Noise key again. The wallet uses the in-memory directory and verifies certificate trust, address and SPKI before submitting a package.
- Discovery carries no miner work, payouts or swap packages. Each application still needs working services, network connectivity and any external chains involved in its operation.
