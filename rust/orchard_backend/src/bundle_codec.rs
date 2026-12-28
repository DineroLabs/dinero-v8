//! Canonical inner bundle codec and cryptographic authorization for a single, statically bound suite.
use super::{suite, BUNDLE_VERSION, MAGIC, WIRE_VERSION};
use crate::wire::{Reader, Status, MAX_ACTIONS, MAX_BUNDLE_BYTES, MAX_MONEY};
use nonempty::NonEmpty;
use std::sync::OnceLock;
use suite::{
    bundle::{Authorized, Flags},
    circuit::VerifyingKey,
    primitives::redpallas::{self, Binding},
    Anchor, Bundle, Proof,
};

static VERIFYING_KEY: OnceLock<VerifyingKey> = OnceLock::new();

pub(crate) fn verify(bundle: &Bundle<Authorized, i64>, digest: &[u8; 32]) -> Result<(), Status> {
    // Cheap authorizations first. No verification cache keyed only by
    // effects: proof/signature bytes and the supplied digest both matter.
    for action in bundle.actions() {
        action
            .rk()
            .verify(digest, action.authorization())
            .map_err(|_| Status::SpendSignature)?;
    }
    bundle
        .binding_validating_key()
        .verify(digest, bundle.authorization().binding_signature())
        .map_err(|_| Status::BindingSignature)?;
    let vk = VERIFYING_KEY.get_or_init(|| VerifyingKey::build(BUNDLE_VERSION.circuit_version()));
    bundle.verify_proof(vk).map_err(|_| Status::Proof)
}

use super::action_wire::{read_action, write_action_effect};

pub(crate) fn decode(bytes: &[u8]) -> Result<Bundle<Authorized, i64>, Status> {
    if bytes.len() > MAX_BUNDLE_BYTES {
        return Err(Status::Limit);
    }
    let mut reader = Reader::new(bytes);
    if reader.array::<8>()? != MAGIC || reader.byte()? != WIRE_VERSION {
        return Err(Status::Format);
    }
    let flags = Flags::from_byte(reader.byte()?, BUNDLE_VERSION).ok_or(Status::Format)?;
    let count = reader.u32()? as usize;
    if !(1..=MAX_ACTIONS).contains(&count) {
        return Err(Status::Limit);
    }
    let value_balance = reader.i64()?;
    if value_balance.unsigned_abs() > MAX_MONEY {
        return Err(Status::Money);
    }
    let anchor = Option::<Anchor>::from(Anchor::from_bytes(reader.array::<32>()?))
        .ok_or(Status::Encoding)?;

    let mut actions = Vec::with_capacity(count);
    let mut nullifiers = std::collections::BTreeSet::new();
    for _ in 0..count {
        let action = read_action(&mut reader)?;
        if !nullifiers.insert(action.nullifier().to_bytes()) {
            return Err(Status::DuplicateNullifier);
        }
        actions.push(action);
    }

    let proof_len = reader.u32()? as usize;
    if proof_len != Proof::expected_proof_size(count) {
        return Err(Status::Format);
    }
    let proof = Proof::new(reader.take(proof_len)?.to_vec());
    let binding_signature = redpallas::Signature::<Binding>::from(reader.array::<64>()?);
    reader.finish()?;
    let actions = NonEmpty::from_vec(actions).ok_or(Status::Limit)?;
    Bundle::try_from_parts(
        actions,
        flags,
        value_balance,
        anchor,
        Authorized::from_parts(proof, binding_signature),
        BUNDLE_VERSION,
    )
    .map_err(|_| Status::Format)
}

pub(crate) fn encode(bundle: &Bundle<Authorized, i64>) -> Result<Vec<u8>, Status> {
    if bundle.actions().len() > MAX_ACTIONS {
        return Err(Status::Limit);
    }
    let mut bytes = MAGIC.to_vec();
    bytes.extend_from_slice(&[WIRE_VERSION, bundle.flag_byte()]);
    bytes.extend_from_slice(&(bundle.actions().len() as u32).to_le_bytes());
    bytes.extend_from_slice(&bundle.value_balance().to_le_bytes());
    bytes.extend_from_slice(&bundle.anchor().to_bytes());
    for action in bundle.actions() {
        write_action_effect(&mut bytes, action);
        let sig: [u8; 64] = action.authorization().into();
        bytes.extend_from_slice(&sig);
    }
    let proof = bundle.authorization().proof().as_ref();
    if proof.len() > MAX_BUNDLE_BYTES {
        return Err(Status::Limit);
    }
    bytes.extend_from_slice(&(proof.len() as u32).to_le_bytes());
    bytes.extend_from_slice(proof);
    let signature: [u8; 64] = bundle.authorization().binding_signature().into();
    bytes.extend_from_slice(&signature);
    if bytes.len() > MAX_BUNDLE_BYTES {
        return Err(Status::Limit);
    }
    Ok(bytes)
}
