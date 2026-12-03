# dinero-qt Orchard RPC contract

This is an unqualified desktop integration candidate. `DIN_ENABLE_ORCHARD_UI` remains off by default. The node already implements wallet binding, balances, activation status, structured proof errors and completion by stored request ID. Account discovery and completion-method discovery are implemented in the locally qualified backend. The predecessor desktop candidate passed its selected passive ON/OFF tests; the incoming-history changes here have not been compiled or executed. Actual backend/UI composition and platform qualification remain required. No mainnet activation is scheduled by this work.

## Selection and accounts

`wallet.orchard.getwalletbinding {wallet_name}` returns the selected wallet's binding. Every other `wallet.orchard.*` call carries `wallet_binding`; the node checks it under its actual wallet owner. The UI also checks the wallet, connection and selection generation before dispatch and before consuming replies. A changed endpoint, credentials or datadir revokes the old connection context. This local context token is not a substitute for node-side binding.

The implemented `wallet.orchard.listaccounts {}` command uses the same complete authenticated catalog restoration as balance/operation reads. Its result contains `captured_source_sequence`, `captured_source_digest` and `accounts[]`, with each row carrying `account`, `account_revision`, `account_sequence`, `account_digest`, `checkpoint_height`, and `checkpoint_hash`. IDs need not be consecutive. A missing or malformed catalog refuses; it never returns a successful prefix.

The desktop selects a real returned account, with no default-account probe. Changing selection invalidates old replies and clears the old balance, address and operation view. A payment in progress prevents retargeting to another account. Failed discovery disables payment controls and leaves the balance Unknown. A successful empty catalog can expose an explicit account-zero setup action; only the backend's genuine catalog/seed ownership policy may authorize creation. An empty response never authorizes key regeneration or bypasses recovery.

## Calls and responses

All wallet requests below also carry `wallet_binding`.

| Call | Request fields | Principal result fields |
|---|---|---|
| `wallet.orchard.createaccount` / `getnewaddress` | `account` | `address`, `account`, `revision`; creation requires `requires_sync:true` |
| `wallet.orchard.queueshield` | `account`, `request_id`, `expected_revision`, `payments`, `fee_una` | `operation_id`, `account`, `account_revision`, `durable_state`, `proof_queued`, `existing_request`, `archived` |
| `wallet.orchard.queuespend` | Queue-shield fields plus transparent `outputs` | Same queue result |
| `wallet.orchard.finishshield` / `finishspend` | `account`, `request_id` only | `durable_state`, `txid`, `admitted`, `already_in_mempool`, `submission_code`, `submission_message` |
| `wallet.orchard.listreceived` (draft) | `account`, `offset`, `limit`, optional `expected_revision` | Account/checkpoint/source identities, completeness, exact page bounds and receipt rows |
| `wallet.orchard.listoperations` | `account` | Account revision/delivery checkpoint, captured source checkpoint, `operations[]` |
| `wallet.orchard.getbalance` | `account` | `confirmed_una`, `reserved_confirmed_una`, `unreserved_confirmed_una`, account/revision/checkpoint and `account_caught_up_to_captured_source` |

Balances are authenticated checkpoint observations, not lasting spendability certificates. A lagging checkpoint is displayed as synchronizing. Missing, malformed, wrong-account or stale-revision results display Unknown. The UI rejects invalid integers and inconsistent reserved/unreserved sums.

`orchard.getactivationstatus {}` returns network, selected tip/hash, next height, configured height/branch (or null when unscheduled), state, active-at-tip/next-block flags, wallet backend availability and storage mode. The UI validates these fields against the selected connection's network; unknown or inactive rules disable payment effects. The source command does not schedule activation. No countdown or production height is embedded in this UI.

## Payment identity and resumption

A new payment owns one nonzero 32-byte request ID and its original recipients/amounts/fee. A queue retry retains this identity. Once the node owns the stored request, completion sends only account and request ID; it does not choose new inputs or create another payment. Structured `proof_not_ready` with `proof_state` distinguishes queued/running/missing/failed/ready observations. Stale revision and request-ID conflict are distinct errors; the UI does not classify proof status by error-text matching. A queued spend whose fee is below the node's relay minimum at the spend's exact size is refused before anything is reserved, with `error_code` `fee_below_minimum`, `retryable=false`, `required_fee_una` (the smallest fee admission accepts for the notes chosen at the refused fee) and `virtual_size`. A higher fee raises the amount the notes must cover and can change which notes are chosen, so a retry at that fee can be refused again with a new figure; clients re-price on each refusal. `finishspend` and `finishshield` check the same floor again just before a `reserved` operation would be signed, at the exact size of the transaction about to be committed. A shield's size is known only at that point, because shields have no queue-time check. A refusal returns the same `fee_below_minimum` fields. The operation stays `reserved`, nothing is signed, and retrying it at its stored fee is refused again: cancel it with `cancelreserved` and send a new request at the named fee. An operation that is already `signed` is resent unchanged.

`listoperations` rows carry operation ID, reserved/signed state, optional transaction ID and authenticated chain observation. Completion discovery adds `completion_method` only when the authenticated stored request has exactly one committed shield/spend kind. The UI allowlists the two finish methods. Legacy rows without this field stay visible and cannot be guessed into a resumable payment.

After reopening, discovery alone never sends a payment. The user selects a stored operation and confirms **Resume saved payment**. Selection, binding, generation, revision and operation details are checked again after the dialog. This flow holds no recipient or fee data and cannot queue a new payment. Recipients are not persisted by the UI. Unknown pending operations block starting another payment in the selected account.

`wallet.orchard.cancelreserved {account, operation_id}` removes one `reserved` (unsigned) operation and releases what it held: its notes, or a shield's transparent inputs and change, which live only in that entry. Success returns `account`, `operation_id`, the new `account_revision` and `cancelled=true`. The operation is removed, not archived, so `listoperations` no longer lists it. Its in-memory proof is cancelled or its finished result discarded. A `signed` operation refuses with `operation_signed` and an unknown ID with `operation_not_found` (both `retryable=false`), and nothing changes. A signed operation's bytes may already be in a mempool, so releasing its notes is a separate design. The call needs an unlocked wallet, and read-only RPC refuses it.

`wallet.orchard.estimatefee {account, payments, outputs}` reports, without reserving anything, the fee a send or unshield of that intent needs on this node: `{account, account_revision, required_fee_una, virtual_size, actions}`. `payments` and `outputs` have exactly the shape `queuespend` takes. It runs the same note selection and sizing as `queuespend` and repeats them until the fee covers the size that fee itself produces (a higher fee can take one more note or change whether there is a change output). The answer is advice for the client's fee field: `queuespend` checks again and may still refuse with `fee_below_minimum` if the account changed in between. If the account cannot pay the amounts plus that fee it refuses with `error_code` `insufficient_funds` (`retryable` false). There is no estimate for a shield: its size depends on the public coins it spends and is checked when it is finished, before it is signed. The method is not on the read-only allow list.

Queued, proving and proof-ready states are distinct from submission. Admission or already-in-mempool means Submitted, not Confirmed. Confirmation/conflict comes from the account's authenticated block observation; reorgs can change that observation. An in-flight request may finish for the original wallet after a UI switch; the app warns and requires that wallet/node to be checked.

## Remaining work

- Compile and execute the incoming-history parser/widget cases and retain the qualified account-selector/resumption cases in fresh Qt ON/OFF builds and mapped project sanitizer checks.
- Qualify actual desktop-to-node requests and packaged desktop builds. Passive injected replies do not prove this composition.
- Qualify the drafted authenticated incoming-history backend and desktop view, including spent receipts, revision-bound pages, reopen/reorg and unavailable legacy history. `listoperations` contains initiated operations; current unspent notes are not complete incoming history.
- Complete whole-node restart/reindex/reorg, platform/load and release gates before enabling the feature for release.

Legacy shielded-holder recovery and private Orchard covenants remain outside this UI's scope. No legacy “move everything out” action is added.

## Incoming-history composition draft

The received-history candidate adds `wallet.orchard.listreceived` pages of 100 from the draft backend receipt owner. Account/revision/offset/limit/checkpoint/source/EOF fields and every row are validated before display. External receipts and internal change remain distinct; spent receipts are included without a spendability claim. Next/previous retain expected_revision, while refresh starts at the latest revision. Old transport tags/wallet generations cannot replace a current page. Malformed, stale, wrong-account or incomplete legacy history clears the display; it is never an empty-history claim.

Only one page is displayed; no prefix is labelled the entire history. Amounts format exactly in DIN; txid/recipient/memo hex are shown as plain item text/tooltips. No private history is persisted by the app. This is uncompiled composition work atop the Qt account candidate and unqualified backend received-history draft; it establishes no GUI/backend/HTTP/IPC/release readiness.
