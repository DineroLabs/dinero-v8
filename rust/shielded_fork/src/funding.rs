//! Kind 4: public coins enter the native pool. The amount is public. Nothing here
//! checks that a coin exists or that its owner signed: the host does both, with the
//! digest below as the message.
use crate::{
    candidate, native, put_bundle, signing_digest, sized,
    wire::{Reader, Status, MAX_ACTIONS, MAX_MONEY},
    ChainDomain, Intent, NativeBundle, Payout, MAX_TRANSACTION_BYTES,
};

const MAX_ITEMS: usize = 4096;
const MAX_WITNESS_PER_INPUT: usize = 100;
const MAX_WITNESS_ITEM: usize = 10_000;
const MAX_SCRIPT: usize = 10_000;

#[derive(Clone, Debug, Eq, PartialEq)]
pub struct Input {
    pub txid: [u8; 32],
    pub vout: u32,
    pub sequence: u32,
    pub witness: Vec<Vec<u8>>,
}

/// The output an input spends, resolved by the host from its own coin view.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct Coin {
    pub txid: [u8; 32],
    pub vout: u32,
    pub sequence: u32,
    pub amount: u64,
    pub script: Vec<u8>,
}

/// Everything the digest covers besides the chain, the fee and the bundle.
pub(crate) struct Public<'a> {
    pub(crate) coins: &'a [Coin],
    pub(crate) change: Option<&'a Payout>,
    pub(crate) lock_time: u32,
}

impl Public<'_> {
    pub(crate) fn encode(&self, out: &mut Vec<u8>) {
        out.extend_from_slice(&(self.coins.len() as u32).to_le_bytes());
        for coin in self.coins {
            out.extend_from_slice(&coin.txid);
            out.extend_from_slice(&coin.vout.to_le_bytes());
            out.extend_from_slice(&coin.sequence.to_le_bytes());
            out.extend_from_slice(&coin.amount.to_le_bytes());
            put_bundle(out, &coin.script);
        }
        out.extend_from_slice(&u32::from(self.change.is_some()).to_le_bytes());
        if let Some(change) = self.change {
            change.encode(out);
        }
        out.extend_from_slice(&self.lock_time.to_le_bytes());
    }

    /// What enters the pool: every spent coin, less the change and the fee.
    fn deposit(&self, fee: u64) -> Result<u64, Status> {
        if self.coins.is_empty() || self.coins.len() > MAX_ITEMS {
            return Err(Status::Limit);
        }
        let mut seen = std::collections::BTreeSet::new();
        let mut total = 0u64;
        for coin in self.coins {
            if !seen.insert((coin.txid, coin.vout)) || coin.script.len() > MAX_SCRIPT {
                return Err(Status::Format);
            }
            total = total
                .checked_add(coin.amount)
                .filter(|sum| *sum <= MAX_MONEY)
                .ok_or(Status::Money)?;
        }
        total
            .checked_sub(self.change.map_or(0, |c| c.amount))
            .and_then(|rest| rest.checked_sub(fee))
            .filter(|rest| *rest > 0)
            .ok_or(Status::Money)
    }
}

/// The one digest for wallets and nodes. It exists only when the coins pay for exactly
/// what the bundle creates, so nobody can sign or verify an unbalanced funding.
pub(crate) fn digest(
    chain: ChainDomain,
    fee: u64,
    public: Public<'_>,
    value_balance: i64,
    effect: [u8; 32],
) -> Result<[u8; 32], Status> {
    if i64::try_from(public.deposit(fee)?).ok() != value_balance.checked_neg() {
        return Err(Status::BalanceMismatch);
    }
    Ok(signing_digest(chain, fee, Intent::Funding(public), effect))
}

/// Creates notes and spends none, so its anchor carries no meaning and has one value.
pub(crate) fn check_role(bundle: &NativeBundle) -> Result<(), Status> {
    if bundle.flags() != &candidate::bundle::Flags::SPENDS_DISABLED
        || bundle.anchor() != &candidate::Anchor::empty_tree()
        || bundle.actions().len() > MAX_ACTIONS
    {
        return Err(Status::Format);
    }
    if *bundle.value_balance() >= 0 {
        return Err(Status::Money);
    }
    Ok(())
}

pub(crate) fn effect<A: candidate::bundle::Authorization>(
    bundle: &candidate::Bundle<A, i64>,
) -> Result<[u8; 32], Status> {
    Ok(bundle
        .commitment(candidate::bundle::TxVersion::V5)
        .map_err(|_| Status::Format)?
        .into())
}

pub(crate) struct Funding {
    pub(crate) inputs: Vec<Input>,
    pub(crate) change: Option<Payout>,
    pub(crate) lock_time: u32,
    pub(crate) bundle: NativeBundle,
}

impl Funding {
    pub(crate) fn new(
        inputs: Vec<Input>,
        change: Option<Payout>,
        lock_time: u32,
        bundle: NativeBundle,
    ) -> Result<Self, Status> {
        if inputs.is_empty() || inputs.len() > MAX_ITEMS {
            return Err(Status::Limit);
        }
        let mut seen = std::collections::BTreeSet::new();
        for input in &inputs {
            let coinbase = input.txid == [0; 32] && input.vout == u32::MAX;
            if coinbase || !seen.insert((input.txid, input.vout)) {
                return Err(Status::Format);
            }
        }
        check_role(&bundle)?;
        Ok(Self {
            inputs,
            change,
            lock_time,
            bundle,
        })
    }

    pub(crate) fn deposit(&self) -> u64 {
        self.bundle.value_balance().unsigned_abs()
    }

    /// The input and output layout is the historical envelope's. Its scriptSig stays,
    /// always empty, so both formats have one size for the same coins.
    pub(crate) fn decode(r: &mut Reader<'_>) -> Result<Self, Status> {
        let count = r.u32()? as usize;
        if count > MAX_ITEMS {
            return Err(Status::Limit);
        }
        let mut inputs = Vec::new();
        let mut items = 0usize;
        for _ in 0..count {
            let (txid, vout) = (r.array()?, r.u32()?);
            if r.u32()? != 0 {
                return Err(Status::Format);
            }
            let sequence = r.u32()?;
            let witnesses = r.u32()? as usize;
            items = items.saturating_add(witnesses);
            if witnesses > MAX_WITNESS_PER_INPUT || items > MAX_ITEMS {
                return Err(Status::Limit);
            }
            let mut witness = Vec::new();
            for _ in 0..witnesses {
                let length = r.u32()? as usize;
                if length > MAX_WITNESS_ITEM {
                    return Err(Status::Limit);
                }
                witness.push(r.take(length)?.to_vec());
            }
            inputs.push(Input {
                txid,
                vout,
                sequence,
                witness,
            });
        }
        let change = match r.u32()? {
            0 => None,
            1 => {
                let amount = u64::from_le_bytes(r.array()?);
                Some(Payout::new(amount, sized(r)?)?)
            }
            _ => return Err(Status::Limit),
        };
        let lock_time = r.u32()?;
        Self::new(inputs, change, lock_time, native::codec::decode(sized(r)?)?)
    }

    pub(crate) fn encode(&self, out: &mut Vec<u8>, witnesses: bool) -> Result<(), Status> {
        out.extend_from_slice(&(self.inputs.len() as u32).to_le_bytes());
        for input in &self.inputs {
            out.extend_from_slice(&input.txid);
            out.extend_from_slice(&input.vout.to_le_bytes());
            out.extend_from_slice(&0u32.to_le_bytes());
            out.extend_from_slice(&input.sequence.to_le_bytes());
            let witness: &[Vec<u8>] = if witnesses { &input.witness } else { &[] };
            out.extend_from_slice(&(witness.len() as u32).to_le_bytes());
            for item in witness {
                put_bundle(out, item);
            }
            if out.len() > MAX_TRANSACTION_BYTES {
                return Err(Status::Limit);
            }
        }
        out.extend_from_slice(&u32::from(self.change.is_some()).to_le_bytes());
        if let Some(change) = &self.change {
            change.encode(out);
        }
        out.extend_from_slice(&self.lock_time.to_le_bytes());
        put_bundle(out, &native::codec::encode(&self.bundle)?);
        Ok(())
    }

    /// `coins` must name this transaction's inputs, in order.
    pub(crate) fn digest(
        &self,
        chain: ChainDomain,
        fee: u64,
        coins: &[Coin],
    ) -> Result<[u8; 32], Status> {
        let same = |(input, coin): (&Input, &Coin)| {
            input.txid == coin.txid && input.vout == coin.vout && input.sequence == coin.sequence
        };
        if coins.len() != self.inputs.len() || !self.inputs.iter().zip(coins).all(same) {
            return Err(Status::Format);
        }
        let public = Public {
            coins,
            change: self.change.as_ref(),
            lock_time: self.lock_time,
        };
        digest(
            chain,
            fee,
            public,
            *self.bundle.value_balance(),
            effect(&self.bundle)?,
        )
    }
}
