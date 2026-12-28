# Dinero v8.3.0

**Update before block 250,000** (around January 20, 2027). From that block on, private coins use new
rules. Older versions cannot follow the chain past it. This applies to every
node, miner, pool, exchange and wallet.

## Private coins: Dinero's own shielded pool

- From block 250,000, private payments use Dinero's own shielded pool, built on
  the open-source Orchard and Halo 2 technology. The authors of that technology
  are named in the credits file of every download. They have not reviewed or
  endorsed this version.
- No independent cryptographer has reviewed the new pool. The review package is
  in `rust/shielded_fork/audit/EXTERNAL_REVIEW.md`.
- Private coins you already have stay yours and stay in your private balance.
  After block 250,000 they need one update before you can spend them: the
  wallet offers it with one button. The amount stays private, only the network
  fee is public, and there is no deadline.
- New private addresses start with `dinsh1`. Ask for a new address after block
  250,000. An old `dinorch1` address cannot receive from then on, and the wallet
  says so before anything is sent.
- A private payment that no block took before 250,000 is cancelled. The wallet
  gives its coins back after ten more blocks.
- The same recovery words keep working, also for the new private coins. Wallet
  backups stay valid.

Public addresses, public coins, block rewards, mining and the supply do not
change.

## Nodes and miners

- The change to the new rules needs no setting. Every download contains it.
- The minimum chain work, which a new node expects before it downloads blocks or
  loads a snapshot, now belongs to block 210,111 instead of 13,000.
- From block 250,000, an updated node disconnects peers that still use the old
  rules and tells them to update.
- A node or wallet that is updated late catches up by itself, also when it has
  followed or mined blocks of the old rules in the meantime.
- A node that was started from a snapshot still checks its private history after
  every start, but much faster: private coins can be used after about 10 to 12
  minutes instead of about 35.
- Improves how nodes handle blocks they cannot verify, so they keep following
  the best valid chain. All node operators should update.
- After two miners find a block at the same time, all nodes agree on one chain
  much sooner. A node now tells its peers about every change to a longer branch,
  and asks the next peer at once when one does not have a block.
- A node keeps up with its peers when blocks arrive out of order.
- The separate swap watchtower reads blocks with private payments. Update it
  together with the node.
- Phone apps need their own update before block 250,000. An app that is not
  updated stops at that block.
- A node that was started from a snapshot keeps one wallet up to date. A second
  wallet on it could show a balance of 0. The node now says what is wrong and
  names the step that brings both wallets back. The coins were never affected.

## Restoring a wallet from its recovery words

- The words bring back your public coins and private account 0, the one the app
  uses. If you made more private accounts with the command line, keep the wallet
  file: the words alone do not bring those accounts back yet.
- Restoring needs the whole chain, because a snapshot does not contain the older
  blocks. On a node that was started from a snapshot, the wallet now says so
  instead of showing a balance of 0, and offers to set up a folder with the whole
  chain. Your coins were never affected.
- On a node with the whole chain, public coins appear first and no longer wait
  for the private ones, and private coins come back much faster.
- A wallet that was restored from its words looks once more for its addresses
  after the update.
- The node stops promptly while a wallet is still being restored.
- A wallet with private coins catches up by itself after its chain data was
  deleted and downloaded again, after a start from a newer snapshot, and in a
  copied folder. Before, it could stop catching up. The coins were never
  affected.
- On a node that was started from a snapshot, the private coins of a restored
  or older wallet now follow every new block.
- An older backup of the wallet file that is put back into the folder now catches
  up by itself, with the addresses that were given out after the backup. It
  also works beside newer quantum-safe keys, with and without a password.
- A node that was started from a snapshot cannot show older public coins of a
  restored or older wallet. The wallet now says so; a folder with the whole chain
  shows them.
- "Rescan wallet" no longer ends with an error on a node with the whole chain. No
  coins were lost by it.

## Payments from the public balance

- "Max" on the Send page works for every wallet. It offers the public coins that
  can be sent now, less the exact fee, and leaves out private, maturing and
  locked coins. Before, the wallet often refused the amount.
- A wallet with very many coins, for example a miner's, may need several payments
  for a large amount: one payment can take about 920 coins. "Max" offers what
  fits and tells you, and the wallet names the most that can be sent at once.
  Before, such a payment could never be mined and kept its coins locked. A
  wallet with such a payment frees the coins by itself after the update.
- Tiny coins that are worth less than the fee for spending them stay in the
  wallet. Before, many of them could make the wallet refuse an amount that it
  could pay.
- A wallet with thousands of coins answers within seconds while a payment waits.
  Before, its coin list and each new payment could take half a minute or longer.
- A payment that your node refuses is no longer kept, and its coins stay free.
- You can pay while a deposit into your private balance is being prepared. The
  balance shows the coins that the deposit needs as locked, and a payment uses
  the others.
- A payment or deposit that can never be mined any more, for example because the
  same coins were spent from another device with the same words, or because a
  coin it used was undone, no longer keeps its other coins locked. They are free
  again after 100 blocks, and the history shows the payment as expired.
- Finished payments no longer fill up the wallet's internal list, so a wallet
  that is used a lot stays quick.

Before upgrading, keep your recovery phrase and wallet backup secure. Shut
down the old app before opening its wallet with the new version.
