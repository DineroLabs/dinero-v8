// A migration leg carries only public action data. Its value and commitment
// opening exist only in the wallet. This module is compiled for each leg type.
use super::{suite, BUNDLE_VERSION, FLAGS, LEG_TAG};
use crate::wire::{Reader, Status, MAX_ACTIONS, MAX_BUNDLE_BYTES};
use nonempty::NonEmpty;
use sha2::{Digest, Sha256};
use std::{collections::BTreeSet, sync::OnceLock};
use suite::{
    bundle::Authorized,
    circuit::VerifyingKey,
    primitives::redpallas::{Signature, SpendAuth},
    Action, Anchor, Bundle, Proof,
};

type SignedAction = Action<Signature<SpendAuth>>;
static VK: OnceLock<VerifyingKey> = OnceLock::new();

pub(crate) struct Leg {
    pub(crate) actions: NonEmpty<SignedAction>,
    pub(crate) anchor: Anchor,
    proof: Proof,
}

pub(crate) fn effect<T>(anchor: Anchor, actions: &NonEmpty<Action<T>>) -> [u8; 32] {
    let mut hash = Sha256::new();
    hash.update(b"DIN/shielded/migration-leg/v1\0");
    hash.update(LEG_TAG);
    hash.update(anchor.to_bytes());
    hash.update((actions.len() as u32).to_le_bytes());
    let mut public = Vec::new();
    for action in actions {
        public.clear();
        super::action_wire::write_action_effect(&mut public, action);
        hash.update(&public);
    }
    hash.finalize().into()
}

impl Leg {
    pub(crate) fn from_signed(bundle: Bundle<Authorized, i64>) -> Result<Self, Status> {
        if bundle.flags() != &FLAGS || bundle.actions().len() > MAX_ACTIONS {
            return Err(Status::Format);
        }
        Ok(Self {
            anchor: *bundle.anchor(),
            actions: bundle.actions().clone(),
            proof: bundle.authorization().proof().clone(),
        })
    }

    #[cfg(test)]
    pub(crate) fn from_adversarial_bundle_for_test(bundle: Bundle<Authorized, i64>) -> Self {
        // A hostile wire sender can omit the builder's flags and claim this
        // leg's fixed role. Test that proof verification still enforces it.
        Self {
            anchor: *bundle.anchor(),
            actions: bundle.actions().clone(),
            proof: bundle.authorization().proof().clone(),
        }
    }

    pub(crate) fn decode(bytes: &[u8]) -> Result<Self, Status> {
        if bytes.len() > MAX_BUNDLE_BYTES {
            return Err(Status::Limit);
        }
        let mut r = Reader::new(bytes);
        if r.take(LEG_TAG.len())? != LEG_TAG {
            return Err(Status::Format);
        }
        let count = r.u32()? as usize;
        if !(1..=MAX_ACTIONS).contains(&count) {
            return Err(Status::Limit);
        }
        let anchor = Option::from(Anchor::from_bytes(r.array()?)).ok_or(Status::Encoding)?;
        let mut nfs = BTreeSet::new();
        let mut actions = Vec::with_capacity(count);
        for _ in 0..count {
            let action = super::action_wire::read_action(&mut r)?;
            if !nfs.insert(action.nullifier().to_bytes()) {
                return Err(Status::DuplicateNullifier);
            }
            actions.push(action);
        }
        // The proof length is fixed by the action count.
        let proof = Proof::new(r.take(Proof::expected_proof_size(count))?.to_vec());
        r.finish()?;
        Ok(Self {
            actions: NonEmpty::from_vec(actions).ok_or(Status::Limit)?,
            anchor,
            proof,
        })
    }

    pub(crate) fn encode(&self) -> Vec<u8> {
        let mut bytes = LEG_TAG.to_vec();
        bytes.extend_from_slice(&(self.actions.len() as u32).to_le_bytes());
        bytes.extend_from_slice(&self.anchor.to_bytes());
        for action in &self.actions {
            super::action_wire::write_action_effect(&mut bytes, action);
            let signature: [u8; 64] = action.authorization().into();
            bytes.extend_from_slice(&signature);
        }
        bytes.extend_from_slice(self.proof.as_ref());
        bytes
    }

    pub(crate) fn verify(&self, digest: &[u8; 32]) -> Result<(), Status> {
        for action in &self.actions {
            action
                .rk()
                .verify(digest, action.authorization())
                .map_err(|_| Status::SpendSignature)?;
        }
        let instances: Vec<_> = self
            .actions
            .iter()
            .map(|a| a.to_instance(FLAGS, self.anchor))
            .collect();
        self.proof
            .verify(
                VK.get_or_init(|| VerifyingKey::build(BUNDLE_VERSION.circuit_version())),
                &instances,
            )
            .map_err(|_| Status::Proof)
    }
}
