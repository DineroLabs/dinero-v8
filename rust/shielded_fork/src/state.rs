//! In-memory block connection at the fork boundary. Inputs describing the parent
//! come from the host's validated history. Persistent storage is a host integration.
use crate::{candidate, wire::MAX_MONEY, Body, ChainDomain, Network, Status, Transaction};
use incrementalmerkletree::frontier::Frontier;
use std::collections::BTreeSet;

type Tree = Frontier<candidate::tree::MerkleHashOrchard, 32>;
type Hash = [u8; 32];

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct Tip {
    pub height: u32,
    pub hash: Hash,
}

/// Historical roots and spent identifiers from the selected parent. Supplying
/// only the latest root would exclude valid witnesses held by offline wallets.
pub struct LegacySnapshot {
    pub balance: u64,
    pub anchors: BTreeSet<Hash>,
    pub nullifiers: BTreeSet<Hash>,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum ConnectError {
    Inactive,
    WrongParent,
    UnknownAnchor,
    SpentNullifier,
    Supply,
    FullTree,
    InvalidBundle(Status),
}

/// The executable rehearsal accepts an explicit regtest activation height.
/// Mainnet and testnet have no activation configured.
#[derive(Clone, Copy)]
pub struct Rules {
    domain: ChainDomain,
    height: Option<u32>,
}

impl Rules {
    pub fn disabled(domain: ChainDomain) -> Self {
        Self {
            domain,
            height: None,
        }
    }

    pub fn regtest(domain: ChainDomain, activation_height: u32) -> Result<Self, ConnectError> {
        if domain.network != Network::Regtest || activation_height == 0 {
            return Err(ConnectError::Inactive);
        }
        Ok(Self {
            domain,
            height: Some(activation_height),
        })
    }

    pub fn active(&self, height: u32) -> bool {
        self.height.is_some_and(|start| height >= start)
    }

    fn withdrawals_active(&self, height: u32) -> bool {
        self.height
            .and_then(|h| h.checked_add(2))
            .is_some_and(|start| height >= start)
    }
}

struct Undo {
    previous_tip: Tip,
    shielded_supply: u64,
    frontier: Tree,
    added_anchor: Option<Hash>,
    old_nullifiers: BTreeSet<Hash>,
    new_nullifiers: BTreeSet<Hash>,
}

pub struct ForkState {
    rules: Rules,
    tip: Tip,
    shielded_supply: u64,
    old_anchors: BTreeSet<Hash>,
    new_anchors: BTreeSet<Hash>,
    old_nullifiers: BTreeSet<Hash>,
    new_nullifiers: BTreeSet<Hash>,
    frontier: Tree,
    undo: Vec<Undo>,
}

/// A block stages its frontier and pool deltas until every transaction verifies.
/// This also catches attempts to spend a nullifier twice in the same block.
fn stage_nullifiers(
    known: &BTreeSet<Hash>,
    staged: &mut BTreeSet<Hash>,
    values: impl Iterator<Item = Hash>,
) -> Result<(), ConnectError> {
    for value in values {
        if known.contains(&value) || !staged.insert(value) {
            return Err(ConnectError::SpentNullifier);
        }
    }
    Ok(())
}

impl ForkState {
    pub fn from_activation_parent(
        rules: Rules,
        tip: Tip,
        snapshot: LegacySnapshot,
    ) -> Result<Self, ConnectError> {
        if tip.height.checked_add(1).is_none() || rules.height != tip.height.checked_add(1) {
            return Err(ConnectError::Inactive);
        }
        if snapshot.balance > MAX_MONEY {
            return Err(ConnectError::Supply);
        }
        Ok(Self {
            rules,
            tip,
            shielded_supply: snapshot.balance,
            old_anchors: snapshot.anchors,
            new_anchors: BTreeSet::new(),
            old_nullifiers: snapshot.nullifiers,
            new_nullifiers: BTreeSet::new(),
            frontier: Tree::empty(),
            undo: Vec::new(),
        })
    }

    pub fn tip(&self) -> Tip {
        self.tip
    }
    pub fn shielded_supply(&self) -> u64 {
        self.shielded_supply
    }
    pub fn root(&self) -> Hash {
        self.frontier.root().to_bytes()
    }

    /// Both hashes are supplied by the host that checked the block header. Returns
    /// total fees for the host's coinbase accounting. Spend anchors must already
    /// belong to the active parent at the start of the block.
    pub fn connect(
        &mut self,
        parent: Tip,
        next: Hash,
        txs: &[Transaction],
    ) -> Result<u64, ConnectError> {
        if parent != self.tip {
            return Err(ConnectError::WrongParent);
        }
        let height = parent
            .height
            .checked_add(1)
            .ok_or(ConnectError::WrongParent)?;
        if !self.rules.active(height) {
            return Err(ConnectError::Inactive);
        }
        let mut frontier = self.frontier.clone();
        let mut supply = self.shielded_supply;
        let mut old_nullifiers = BTreeSet::new();
        let mut new_nullifiers = BTreeSet::new();
        let mut fees = 0u64;
        for tx in txs {
            if tx.payout().is_some() && !self.rules.withdrawals_active(height) {
                return Err(ConnectError::Inactive);
            }
            match &tx.body {
                Body::Migration { exit, .. } => {
                    if !self.old_anchors.contains(&exit.anchor.to_bytes()) {
                        return Err(ConnectError::UnknownAnchor);
                    }
                    stage_nullifiers(
                        &self.old_nullifiers,
                        &mut old_nullifiers,
                        exit.actions.iter().map(|a| a.nullifier().to_bytes()),
                    )?;
                }
                Body::Spend(bundle, _)
                    if !self.new_anchors.contains(&bundle.anchor().to_bytes()) =>
                {
                    return Err(ConnectError::UnknownAnchor)
                }
                Body::Spend(_, _) => (),
            }
            stage_nullifiers(
                &self.new_nullifiers,
                &mut new_nullifiers,
                tx.new_actions().iter().map(|a| a.nullifier().to_bytes()),
            )?;
            // Only the explicit fee and any transparent payout leave the combined reserve.
            let debit = tx.fee() + tx.payout().map_or(0, |p| p.amount);
            supply = supply.checked_sub(debit).ok_or(ConnectError::Supply)?;
            fees = fees
                .checked_add(tx.fee())
                .filter(|v| *v <= MAX_MONEY)
                .ok_or(ConnectError::Supply)?;
            tx.verify_authorizations(self.rules.domain)
                .map_err(ConnectError::InvalidBundle)?;
            for action in tx.new_actions() {
                if !frontier.append(candidate::tree::MerkleHashOrchard::from_cmx(action.cmx())) {
                    return Err(ConnectError::FullTree);
                }
            }
        }
        let added_anchor = if txs.is_empty() {
            None
        } else {
            let root = frontier.root().to_bytes();
            self.new_anchors.insert(root).then_some(root)
        };
        self.old_nullifiers.extend(&old_nullifiers);
        self.new_nullifiers.extend(&new_nullifiers);
        self.undo.push(Undo {
            previous_tip: self.tip,
            shielded_supply: std::mem::replace(&mut self.shielded_supply, supply),
            frontier: std::mem::replace(&mut self.frontier, frontier),
            added_anchor,
            old_nullifiers,
            new_nullifiers,
        });
        self.tip = Tip { height, hash: next };
        Ok(fees)
    }

    pub fn disconnect(&mut self, tip: Tip) -> Result<(), ConnectError> {
        if tip != self.tip {
            return Err(ConnectError::WrongParent);
        }
        let undo = self.undo.pop().ok_or(ConnectError::WrongParent)?;
        if let Some(root) = undo.added_anchor {
            self.new_anchors.remove(&root);
        }
        for nf in undo.old_nullifiers {
            self.old_nullifiers.remove(&nf);
        }
        for nf in undo.new_nullifiers {
            self.new_nullifiers.remove(&nf);
        }
        self.frontier = undo.frontier;
        self.shielded_supply = undo.shielded_supply;
        self.tip = undo.previous_tip;
        Ok(())
    }
}
