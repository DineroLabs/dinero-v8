# DineroCoin RPC API Reference

**Auto-generated:** 2025-11-03 02:15:44

**Total Methods:** 60

**Discovery Version:** 2.0

**Schema:** din.discovery.v2

---

## Table of Contents

- [Blockchain](#blockchain)
- [Wallet](#wallet)
- [Websocket](#websocket)
- [Discovery](#discovery)
- [Hardware_Wallet](#hardware_wallet)

---

## Blockchain

**Methods in this category:** 5

### getbestblockhash

**Category:** `blockchain`

Returns the hash of the best (tip) block

**Parameters:** None

**Returns:** `string` - Block hash as hex string

**Example:**

```bash
dinero-cli getbestblockhash
```

---

### getblockcount

**Category:** `blockchain`

Returns the number of blocks in the blockchain

**Parameters:** None

**Returns:** `number` - Current block height

**Example:**

```bash
dinero-cli getblockcount
```

---

### getblockheader

**Category:** `blockchain`

Returns block header information by hash

Note: `utreexo_root` is the legacy display-order hex form for compatibility. Use `utreexo_root_raw` when comparing against raw header bytes, `wallet.getproofbundle.accumulator_root`, or `blockchain.getutreexocommitment`.

**Parameters:**

  - **`hash`** (string) *(required)*: Block hash (64-character hex string)

**Returns:** `object` - Block header information

**Example:**

```bash
dinero-cli getblockheader "hash_value"
```

---

### getchaintips

**Category:** `blockchain` (alias of `blockchain.getchaintips`)

Returns information about all known tips in the block tree: the active chain,
branches abandoned by a reorg, header-only branches and invalid branches
(Bitcoin Core semantics).

**Parameters:** None

**Returns:** `array` - one object per tip, sorted by chainwork descending:

| Field | Type | Meaning |
|-------|------|---------|
| `height` | number | Height of the tip |
| `hash` | string | Block hash of the tip |
| `branchlen` | number | `0` for the active tip; otherwise blocks between the tip and its fork point with the active chain |
| `status` | string | `active`, `valid-fork` (fully validated, not active — e.g. abandoned by a reorg), `valid-headers` (bodies present, never fully validated), `headers-only` (no bodies), `invalid` |
| `chainwork` | string | Total chainwork up to this tip (hex) |

Branches whose fork point is more than 2016 blocks below the active tip are
omitted so a call stays bounded.

**Example:**

```bash
dinero-cli getchaintips
# [
#   {"height": 9, "hash": "…", "branchlen": 0, "status": "active",     "chainwork": "…"},
#   {"height": 8, "hash": "…", "branchlen": 2, "status": "valid-fork", "chainwork": "…"}
# ]
```

---

### getdifficulty

**Category:** `blockchain`

Returns the current network difficulty

**Parameters:** None

**Returns:** `number` - Current mining difficulty (1.0 minimum)

**Example:**

```bash
dinero-cli getdifficulty
```

---

## Wallet

**Methods in this category:** 40

### backupwallet

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli backupwallet
```

---

### combinepsbt

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli combinepsbt
```

---

### createhdwallet

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli createhdwallet
```

---

### createrawtransaction

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli createrawtransaction
```

---

### decoderawtransaction

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli decoderawtransaction
```

---

### deriveaddress

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli deriveaddress
```

---

### dumpprivkey

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli dumpprivkey
```

---

### dumpwallet

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli dumpwallet
```

---

### encryptwallet

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli encryptwallet
```

---

### exportcsv

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli exportcsv
```

---

### finalizepsbt

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli finalizepsbt
```

---

### generateqrcode

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli generateqrcode
```

---

### getbalance

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli getbalance
```

---

### getlabel

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli getlabel
```

---

### getnewaddress

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli getnewaddress
```

---

### getrawtransaction

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli getrawtransaction
```

---

### getsyncstate

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli getsyncstate
```

---

### getwalletinfo

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli getwalletinfo
```

---

### getwalletstatus

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli getwalletstatus
```

---

### importprivkey

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli importprivkey
```

---

### importwallet

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli importwallet
```

---

### listaddresses

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli listaddresses
```

---

### listaddresseswithbalances

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli listaddresseswithbalances
```

---

### listtransactions

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli listtransactions
```

---

### listunspent

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli listunspent
```

---

### notarizebackup

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli notarizebackup
```

---

### restorewallet

**Category:** `wallet`

The `wallet.restore` mnemonic-recovery handler requires a new wallet name.
An existing name or database file is refused; `replace_existing=true` cannot
allow overwrite. The original wallet remains accessible with its original
passphrase. Use a different name for the recovered wallet.

Positional parameters: wallet name, mnemonic, optional BIP39 passphrase,
optional encryption password, policy (`bip86`), optional expected first address,
and optional checksum bypass. Named parameters use `name`, `mnemonic`,
`passphrase`, `password`, `policy`, `expected_first_address`, and `skip_checksum`.

Successful recovery returns `success`, `wallet_name`, `first_address`,
`encrypted`, and the derived receive-address gap window. Recovery from a mnemonic
does not include separately imported keys or a historical random PQ master.

**A new wallet from the open one.** A wallet from before private accounts
(`wallet_scope` is `legacy_transparent_only`) cannot be given a private address.
With the named parameters `name`, `from_open_wallet=true` and `password` the node
makes a new wallet from the seed of the open one instead of from words. It has
every address the old wallet gave out, and a private account. The old wallet is
only read and may stay locked; nothing is sent. `password` is its password and
becomes the password of the new wallet; leave it out if there is none.

The reply also has `copied_from`, and `coins_not_copied`: the DIN that stay in the
old wallet only, because they belong to imported keys or contracts. A wallet
without recovery words gives a new one without words (`mnemonic_exportable` is
false), so back up its file. If the new wallet cannot be completed it is removed
and the old one is open again.

Refusals change nothing and carry an `error_code`: `wallet_copy_with_words`,
`wallet_not_open`, `wallet_copy_not_needed`, `wallet_has_no_password`,
`wallet_password_wrong`, `wallet_copy_other_addresses`. Like every restore it
needs a node that was synced from the first block.

```bash
dinero-cli wallet.restore '{"name":"Savings 2","from_open_wallet":true,"password":"..."}'
```

---

### scanutxos

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli scanutxos
```

---

### sendrawtransaction

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli sendrawtransaction
```

---

### sendtoaddress

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli sendtoaddress
```

---

### setlabel

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli setlabel
```

---

### settxfee

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli settxfee
```

---

### signrawtransactionwithwallet

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli signrawtransactionwithwallet
```

---

### validateaddress

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli validateaddress
```

---

### walletcreatefundedpsbt

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli walletcreatefundedpsbt
```

---

### walletlock

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli walletlock
```

---

### walletpassphrasechange

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli walletpassphrasechange
```

---

### walletprocesspsbt

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli walletprocesspsbt
```

---

### walletrescan

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli walletrescan
```

---

### walletunlock

**Category:** `wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli walletunlock
```

---

## Websocket

**Methods in this category:** 9

### wsGetConnections

**Category:** `websocket`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli wsGetConnections
```

---

### wsGetStatus

**Category:** `websocket`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli wsGetStatus
```

---

### wsGetTopicStats

**Category:** `websocket`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli wsGetTopicStats
```

---

### wsReplay

**Category:** `websocket`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli wsReplay
```

---

### wsSubscribe

**Category:** `websocket`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli wsSubscribe
```

---

### ws_event_types

**Category:** `websocket`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli ws_event_types
```

---

### ws_list_subscriptions

**Category:** `websocket`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli ws_list_subscriptions
```

---

### ws_subscribe

**Category:** `websocket`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli ws_subscribe
```

---

### ws_unsubscribe

**Category:** `websocket`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli ws_unsubscribe
```

---

## Discovery

**Methods in this category:** 2

### rpc.discover

**Category:** `discovery`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli rpc.discover
```

---

### rpc.info

**Category:** `discovery`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli rpc.info
```

---

## Hardware_Wallet

**Methods in this category:** 4

### analyzepsbt

**Category:** `hardware_wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli analyzepsbt
```

---

### enumeratehwdevices

**Category:** `hardware_wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli enumeratehwdevices
```

---

### exportpsbttofile

**Category:** `hardware_wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli exportpsbttofile
```

---

### importpsbtfromfile

**Category:** `hardware_wallet`

*No description available*

**Parameters:** None

**Returns:** *No return information*

**Example:**

```bash
dinero-cli importpsbtfromfile
```

---


---

## Notes

- This documentation is auto-generated from `rpc.discover`
- To regenerate: `python3 scripts/generate_rpc_docs.py`
- For live testing, use: `dinero-cli help <method>` or `dinero-cli <method>`
- Documentation generated from daemon version with 59 RPC methods
