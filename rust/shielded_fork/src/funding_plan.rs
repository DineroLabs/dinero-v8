//! Wallet construction of a funding, and the C entry points for kind 4.
//! Buffer contracts are in the public header.
use crate::{
    candidate,
    consensus::{anchor, frame, nullifier, Effects, PublicPayout},
    ffi::{network, prove_on_wallet_pool},
    funding::{self, Coin, Public},
    native,
    wallet::{self, CandidatePlan},
    wire::{boundary, Reader, MAX_ACTIONS, MAX_BUNDLE_BYTES, MAX_MONEY},
    Body, ChainDomain, Payout, Status, Transaction,
};
use candidate::keys::{FullViewingKey, Scope};
use rand::{rngs::StdRng, SeedableRng, TryRng};
use zeroize::Zeroizing;

const CAPSULE: &[u8; 8] = b"DNOPLN03";
const MEMO: usize = 512;
const PAYMENT: usize = 8 + 43 + MEMO;
const MAX_CAPSULE: usize = 8 + 96 + 32 + 4 + MAX_ACTIONS * PAYMENT + 32;

#[repr(C)]
pub struct FundingCoin {
    txid: [u8; 32],
    vout: u32,
    sequence: u32,
    amount: u64,
    script: *const u8,
    script_len: usize,
}

#[repr(C)]
pub struct FundingContext {
    network: u8,
    genesis: [u8; 32],
    upgrade: u32,
    fee: u64,
    lock_time: u32,
    coins: *const FundingCoin,
    coin_count: usize,
    change: PublicPayout,
}

#[repr(C)]
#[derive(Default)]
pub struct FundingFacts {
    effects: Effects,
    effect: [u8; 32],
    value_balance: i64,
}

#[repr(C)]
pub struct FundingPayment {
    amount: u64,
    receiver: [u8; 43],
    memo: [u8; MEMO],
}

#[repr(C)]
pub struct FundingCapsule {
    len: u32,
    bytes: [u8; MAX_CAPSULE],
}

#[repr(C)]
pub struct FundingBundle {
    len: u32,
    bytes: [u8; MAX_BUNDLE_BYTES],
}

struct Context {
    chain: ChainDomain,
    fee: u64,
    lock_time: u32,
    coins: Vec<Coin>,
    change: Option<Payout>,
}

impl Context {
    unsafe fn read(raw: *const FundingContext) -> Result<Self, Status> {
        let raw = unsafe { raw.as_ref() }.ok_or(Status::NullArgument)?;
        if raw.coins.is_null() {
            return Err(Status::NullArgument);
        }
        if raw.coin_count > 4096 || raw.change.len as usize > raw.change.script.len() {
            return Err(Status::Limit);
        }
        let coins = unsafe { std::slice::from_raw_parts(raw.coins, raw.coin_count) }
            .iter()
            .map(|coin| {
                if coin.script.is_null() {
                    return Err(Status::NullArgument);
                }
                if coin.script_len > 10_000 {
                    return Err(Status::Limit);
                }
                Ok(Coin {
                    txid: coin.txid,
                    vout: coin.vout,
                    sequence: coin.sequence,
                    amount: coin.amount,
                    script: unsafe { std::slice::from_raw_parts(coin.script, coin.script_len) }
                        .to_vec(),
                })
            })
            .collect::<Result<_, _>>()?;
        let change = match raw.change.len as usize {
            0 if raw.change.amount == 0 => None,
            0 => return Err(Status::Format),
            n => Some(Payout::new(raw.change.amount, &raw.change.script[..n])?),
        };
        Ok(Self {
            chain: ChainDomain {
                network: network(raw.network)?,
                genesis: raw.genesis,
                upgrade: raw.upgrade,
            },
            fee: raw.fee,
            lock_time: raw.lock_time,
            coins,
            change,
        })
    }

    fn digest(&self, value_balance: i64, effect: [u8; 32]) -> Result<[u8; 32], Status> {
        let public = Public {
            coins: &self.coins,
            change: self.change.as_ref(),
            lock_time: self.lock_time,
        };
        funding::digest(self.chain, self.fee, public, value_balance, effect)
    }
}

fn facts<A: candidate::bundle::Authorization>(
    bundle: &candidate::Bundle<A, i64>,
    fee: u64,
) -> Result<FundingFacts, Status> {
    if bundle.actions().len() > MAX_ACTIONS {
        return Err(Status::Limit);
    }
    let mut effects = Effects {
        fee,
        native_count: bundle.actions().len() as u32,
        anchor: anchor(bundle.anchor().to_bytes()),
        ..Default::default()
    };
    for (i, action) in bundle.actions().iter().enumerate() {
        effects.native_nullifiers[i] = nullifier(action.nullifier().to_bytes());
        effects.commitments[i] = action.cmx().to_bytes();
    }
    Ok(FundingFacts {
        effects,
        effect: funding::effect(bundle)?,
        value_balance: *bundle.value_balance(),
    })
}

type Payment = (u64, candidate::Address, [u8; MEMO]);

/// One use. The capsule holds private payment data and the construction seed: keep it
/// only inside the wallet's encrypted storage. It rebuilds the same bundle after a restart.
pub struct FundingPlan {
    capsule: Zeroizing<Vec<u8>>,
    bundle: Option<CandidatePlan>,
    effect: [u8; 32],
    value_balance: i64,
}

impl FundingPlan {
    pub(crate) fn new(
        key: &FullViewingKey,
        payments: &[Payment],
        seed: [u8; 32],
    ) -> Result<Self, Status> {
        if payments.is_empty() || payments.len() > MAX_ACTIONS {
            return Err(Status::Limit);
        }
        let mut capsule = Zeroizing::new(Vec::with_capacity(MAX_CAPSULE));
        capsule.extend_from_slice(CAPSULE);
        capsule.extend_from_slice(&key.to_bytes());
        capsule.extend_from_slice(&seed);
        capsule.extend_from_slice(&(payments.len() as u32).to_le_bytes());
        let mut builder = wallet::credit_builder()?;
        let mut total = 0u64;
        for (amount, receiver, memo) in payments {
            total = total
                .checked_add(*amount)
                .filter(|sum| *amount > 0 && *sum <= MAX_MONEY)
                .ok_or(Status::Money)?;
            builder
                .add_output(
                    Some(key.to_ovk(Scope::External)),
                    *receiver,
                    candidate::value::NoteValue::from_raw(*amount),
                    *memo,
                )
                .map_err(|_| Status::Format)?;
            capsule.extend_from_slice(&amount.to_le_bytes());
            capsule.extend_from_slice(&receiver.to_raw_address_bytes());
            capsule.extend_from_slice(memo);
        }
        let (bundle, _) = builder
            .build::<i64>(&mut StdRng::from_seed(seed))
            .map_err(|_| Status::Format)?
            .ok_or(Status::Format)?;
        if *bundle.value_balance() != -(total as i64) {
            return Err(Status::BalanceMismatch);
        }
        let effect = funding::effect(&bundle)?;
        capsule.extend_from_slice(&effect);
        Ok(Self {
            capsule,
            effect,
            value_balance: *bundle.value_balance(),
            bundle: Some(bundle),
        })
    }

    pub(crate) fn restore(key: &FullViewingKey, bytes: &[u8]) -> Result<Self, Status> {
        if bytes.len() > MAX_CAPSULE {
            return Err(Status::Limit);
        }
        let mut r = Reader::new(bytes);
        if r.take(8)? != CAPSULE || r.array::<96>()? != key.to_bytes() {
            return Err(Status::Encoding);
        }
        let seed = Zeroizing::new(r.array::<32>()?);
        let count = r.u32()? as usize;
        if count > MAX_ACTIONS {
            return Err(Status::Limit);
        }
        let mut payments = Zeroizing::new(Vec::with_capacity(count));
        for _ in 0..count {
            payments.push((
                u64::from_le_bytes(r.array()?),
                r.array::<43>()?,
                r.array::<MEMO>()?,
            ));
        }
        let typed = payments
            .iter()
            .map(|(amount, receiver, memo)| Ok((*amount, address(receiver)?, *memo)))
            .collect::<Result<Vec<_>, Status>>()?;
        let plan = Self::new(key, &typed, *seed)?;
        // Covers the effect too: a library that builds another bundle is refused here.
        if plan.capsule.as_slice() != bytes {
            return Err(Status::Encoding);
        }
        Ok(plan)
    }

    #[cfg(test)]
    pub(crate) fn commitment(&self) -> (i64, [u8; 32]) {
        (self.value_balance, self.effect)
    }

    #[cfg(test)]
    pub(crate) fn capsule(&self) -> &[u8] {
        &self.capsule
    }

    /// Consumes the bundle, also when proving fails.
    pub(crate) fn prove(&mut self, digest: [u8; 32]) -> Result<crate::NativeBundle, Status> {
        let bundle = self.bundle.take().ok_or(Status::Format)?;
        let signed = prove_on_wallet_pool(move |rng| wallet::authorize(bundle, digest, &[], rng))?;
        funding::check_role(&signed)?;
        if funding::effect(&signed)? != self.effect {
            return Err(Status::Format);
        }
        native::codec::verify(&signed, &digest)?;
        Ok(signed)
    }
}

fn address(raw: &[u8; 43]) -> Result<candidate::Address, Status> {
    Option::from(candidate::Address::from_raw_address_bytes(raw)).ok_or(Status::Encoding)
}

unsafe fn viewing(key: *const [u8; 96]) -> Result<FullViewingKey, Status> {
    FullViewingKey::from_bytes(unsafe { key.as_ref() }.ok_or(Status::NullArgument)?)
        .ok_or(Status::Encoding)
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_receiver_decode(
    text: *const u8,
    len: usize,
    id: u8,
    out: *mut [u8; 43],
) -> i32 {
    boundary(|| {
        if text.is_null() || out.is_null() {
            return Err(Status::NullArgument);
        }
        if !(1..=90).contains(&len) {
            return Err(Status::Encoding);
        }
        let text = std::str::from_utf8(unsafe { std::slice::from_raw_parts(text, len) })
            .map_err(|_| Status::Encoding)?;
        let raw = wallet::decode_address(text, network(id)?)?.to_raw_address_bytes();
        unsafe { out.write(raw) };
        Ok(())
    })
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_receiver_encode(
    raw: *const [u8; 43],
    id: u8,
    out: *mut [u8; 91],
) -> i32 {
    boundary(|| {
        if out.is_null() {
            return Err(Status::NullArgument);
        }
        let raw = unsafe { raw.as_ref() }.ok_or(Status::NullArgument)?;
        let text = wallet::encode_address(address(raw)?, network(id)?);
        let mut encoded = [0u8; 91];
        encoded[..text.len()].copy_from_slice(text.as_bytes());
        unsafe { out.write(encoded) };
        Ok(())
    })
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_funding_effect(
    p: *const u8,
    n: usize,
    out: *mut FundingFacts,
) -> i32 {
    boundary(|| {
        if out.is_null() {
            return Err(Status::NullArgument);
        }
        crate::fingerprint::check()?;
        let tx = Transaction::decode(unsafe { frame(p, n)? })?;
        let Body::Funding(funding) = &tx.body else {
            return Err(Status::Format);
        };
        unsafe { out.write(facts(&funding.bundle, tx.fee)?) };
        Ok(())
    })
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_funding_digest(
    context: *const FundingContext,
    facts: *const FundingFacts,
    out: *mut [u8; 32],
) -> i32 {
    boundary(|| {
        if out.is_null() {
            return Err(Status::NullArgument);
        }
        let facts = unsafe { facts.as_ref() }.ok_or(Status::NullArgument)?;
        let context = unsafe { Context::read(context)? };
        unsafe { out.write(context.digest(facts.value_balance, facts.effect)?) };
        Ok(())
    })
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_funding_authorize(
    p: *const u8,
    n: usize,
    context: *const FundingContext,
    verify: u8,
    out: *mut [u8; 32],
) -> i32 {
    boundary(|| {
        if out.is_null() {
            return Err(Status::NullArgument);
        }
        if verify > 1 {
            return Err(Status::Format);
        }
        crate::fingerprint::check()?;
        let tx = Transaction::decode(unsafe { frame(p, n)? })?;
        let context = unsafe { Context::read(context)? };
        let Body::Funding(funding) = &tx.body else {
            return Err(Status::Format);
        };
        // The host parsed the same bytes itself. Refuse if the two readings differ.
        if context.fee != tx.fee
            || context.lock_time != funding.lock_time
            || context.change != funding.change
        {
            return Err(Status::Format);
        }
        if verify == 1 {
            tx.verify_spending(context.chain, &context.coins)?;
        }
        unsafe { out.write(tx.digest_spending(context.chain, &context.coins)?) };
        Ok(())
    })
}

unsafe fn give(plan: FundingPlan, out: *mut *mut FundingPlan) {
    unsafe { out.write(Box::into_raw(Box::new(plan))) };
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_funding_plan(
    key: *const [u8; 96],
    payments: *const FundingPayment,
    count: usize,
    out: *mut *mut FundingPlan,
) -> i32 {
    boundary(|| {
        if payments.is_null() || out.is_null() {
            return Err(Status::NullArgument);
        }
        if count == 0 || count > MAX_ACTIONS {
            return Err(Status::Limit);
        }
        let key = unsafe { viewing(key)? };
        let payments = unsafe { std::slice::from_raw_parts(payments, count) }
            .iter()
            .map(|p| Ok((p.amount, address(&p.receiver)?, p.memo)))
            .collect::<Result<Vec<_>, Status>>()?;
        let mut seed = Zeroizing::new([0u8; 32]);
        rand::rngs::SysRng
            .try_fill_bytes(seed.as_mut())
            .map_err(|_| Status::Panic)?;
        unsafe { give(FundingPlan::new(&key, &payments, *seed)?, out) };
        Ok(())
    })
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_funding_restore(
    key: *const [u8; 96],
    bytes: *const u8,
    len: usize,
    out: *mut *mut FundingPlan,
) -> i32 {
    boundary(|| {
        if bytes.is_null() || out.is_null() {
            return Err(Status::NullArgument);
        }
        if len > MAX_CAPSULE {
            return Err(Status::Limit);
        }
        let key = unsafe { viewing(key)? };
        let bytes = unsafe { std::slice::from_raw_parts(bytes, len) };
        unsafe { give(FundingPlan::restore(&key, bytes)?, out) };
        Ok(())
    })
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_funding_plan_facts(
    plan: *const FundingPlan,
    out: *mut FundingFacts,
) -> i32 {
    boundary(|| {
        if out.is_null() {
            return Err(Status::NullArgument);
        }
        let plan = unsafe { plan.as_ref() }.ok_or(Status::NullArgument)?;
        let bundle = plan.bundle.as_ref().ok_or(Status::Format)?;
        unsafe { out.write(facts(bundle, 0)?) };
        Ok(())
    })
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_funding_capsule(
    plan: *const FundingPlan,
    out: *mut FundingCapsule,
) -> i32 {
    boundary(|| {
        if out.is_null() {
            return Err(Status::NullArgument);
        }
        let plan = unsafe { plan.as_ref() }.ok_or(Status::NullArgument)?;
        if plan.bundle.is_none() {
            return Err(Status::Format);
        }
        let mut bytes = [0u8; MAX_CAPSULE];
        bytes[..plan.capsule.len()].copy_from_slice(&plan.capsule);
        unsafe {
            out.write(FundingCapsule {
                len: plan.capsule.len() as u32,
                bytes,
            })
        };
        zeroize::Zeroize::zeroize(&mut bytes);
        Ok(())
    })
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_funding_prove(
    plan: *mut FundingPlan,
    context: *const FundingContext,
    out: *mut FundingBundle,
) -> i32 {
    boundary(|| {
        if out.is_null() {
            return Err(Status::NullArgument);
        }
        let plan = unsafe { plan.as_mut() }.ok_or(Status::NullArgument)?;
        let context = unsafe { Context::read(context)? };
        let digest = context.digest(plan.value_balance, plan.effect)?;
        let encoded = native::codec::encode(&plan.prove(digest)?)?;
        unsafe {
            std::ptr::copy_nonoverlapping(
                encoded.as_ptr(),
                std::ptr::addr_of_mut!((*out).bytes).cast::<u8>(),
                encoded.len(),
            );
            std::ptr::addr_of_mut!((*out).len).write(encoded.len() as u32);
        }
        Ok(())
    })
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_funding_free(plan: *mut FundingPlan) -> i32 {
    boundary(|| {
        if !plan.is_null() {
            drop(unsafe { Box::from_raw(plan) });
        }
        Ok(())
    })
}
