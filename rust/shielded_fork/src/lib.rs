//! Experimental Dinero shielded transactions. The chain supplies the network and upgrade domain.
#![allow(
    clippy::duplicate_mod,
    reason = "the same bounded codecs are compiled against distinct, incompatible cryptographic types"
)]

// Core links one Rust runtime for the historical, exit and native suites.
pub use dinero_orchard_backend as historical_backend;
mod consensus;
mod exit;
mod ffi;
mod legacy;
mod native;
pub mod state;
pub mod wallet;
#[path = "../../orchard_backend/src/wire.rs"]
mod wire;

use dinero_orchard as candidate;
use sha2::{Digest, Sha256};
pub use wire::Status;
use wire::{Reader, MAX_BUNDLE_BYTES, MAX_MONEY};

type NativeBundle = candidate::Bundle<candidate::bundle::Authorized, i64>;
const HEADER: &[u8; 15] = b"\x07\0\0\0\0\0DNORCHTX\x03";
const MAX_TRANSACTION_BYTES: usize = 100_000;

#[repr(u8)]
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Network {
    Main = 0,
    Test = 1,
    Regtest = 2,
}

#[derive(Clone, Copy, Debug)]
pub struct ChainDomain {
    pub network: Network,
    /// Raw wire order, as in the Core transaction signing context.
    pub genesis: [u8; 32],
    pub upgrade: u32,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
#[repr(u8)]
enum Kind {
    Migration = 1,
    Payment = 2,
}

fn signing_digest(
    chain: ChainDomain,
    fee: u64,
    legacy: Option<[u8; 32]>,
    native: [u8; 32],
) -> [u8; 32] {
    let mut hash = Sha256::new();
    hash.update(b"DIN/shielded/private/v1/authorization\0");
    hash.update([chain.network as u8]);
    hash.update(chain.genesis);
    hash.update(chain.upgrade.to_le_bytes());
    hash.update(HEADER);
    hash.update([if legacy.is_some() {
        Kind::Migration
    } else {
        Kind::Payment
    } as u8]);
    hash.update(fee.to_le_bytes());
    if let Some(effect) = legacy {
        hash.update(effect);
    }
    hash.update(native);
    hash.finalize().into()
}

fn sized<'a>(r: &mut Reader<'a>) -> Result<&'a [u8], Status> {
    let length = r.u32()? as usize;
    if length > MAX_BUNDLE_BYTES {
        return Err(Status::Limit);
    }
    r.take(length)
}

fn put_bundle(output: &mut Vec<u8>, bytes: &[u8]) {
    output.extend_from_slice(&(bytes.len() as u32).to_le_bytes());
    output.extend_from_slice(bytes);
}

type BindingSignature =
    candidate::primitives::redpallas::Signature<candidate::primitives::redpallas::Binding>;
type NewAction = candidate::Action<
    candidate::primitives::redpallas::Signature<candidate::primitives::redpallas::SpendAuth>,
>;

enum Body {
    Migration {
        exit: Box<exit::leg::Leg>,
        credit: native::leg::Leg,
        binding: BindingSignature,
    },
    Payment(NativeBundle),
}

pub struct Transaction {
    body: Body,
    fee: u64,
}

impl Transaction {
    fn payment(bundle: NativeBundle, fee: u64) -> Result<Self, Status> {
        if fee > MAX_MONEY {
            return Err(Status::Money);
        }
        if bundle.flags() != &native::BUNDLE_VERSION.default_flags() {
            return Err(Status::Format);
        }
        if *bundle.value_balance() != fee as i64 {
            return Err(Status::BalanceMismatch);
        }
        Ok(Self {
            body: Body::Payment(bundle),
            fee,
        })
    }

    fn migration(
        exit: exit::leg::Leg,
        credit: native::leg::Leg,
        binding: BindingSignature,
        fee: u64,
    ) -> Result<Self, Status> {
        if fee > MAX_MONEY {
            return Err(Status::Money);
        }
        if credit.anchor != candidate::Anchor::empty_tree() {
            return Err(Status::Format);
        }
        Ok(Self {
            body: Body::Migration {
                exit: Box::new(exit),
                credit,
                binding,
            },
            fee,
        })
    }

    pub fn decode(bytes: &[u8]) -> Result<Self, Status> {
        if bytes.len() > MAX_TRANSACTION_BYTES {
            return Err(Status::Limit);
        }
        let mut outer = Reader::new(bytes);
        if outer.take(HEADER.len())? != HEADER {
            return Err(Status::Format);
        }
        let length = outer.u32()? as usize;
        let mut body = Reader::new(outer.take(length)?);
        outer.finish()?;
        let kind = body.byte()?;
        let fee = u64::from_le_bytes(body.array()?);
        let tx = match kind {
            k if k == Kind::Migration as u8 => {
                let exit = exit::leg::Leg::decode(sized(&mut body)?)?;
                let credit = native::leg::Leg::decode(sized(&mut body)?)?;
                Self::migration(
                    exit,
                    credit,
                    BindingSignature::from(body.array::<64>()?),
                    fee,
                )?
            }
            k if k == Kind::Payment as u8 => {
                Self::payment(native::codec::decode(sized(&mut body)?)?, fee)?
            }
            _ => return Err(Status::Format),
        };
        body.finish()?;
        Ok(tx)
    }

    pub fn encode(&self) -> Result<Vec<u8>, Status> {
        let kind = match self.body {
            Body::Migration { .. } => Kind::Migration,
            Body::Payment(_) => Kind::Payment,
        };
        let mut body = vec![kind as u8];
        body.extend_from_slice(&self.fee.to_le_bytes());
        match &self.body {
            Body::Migration {
                exit,
                credit,
                binding,
            } => {
                put_bundle(&mut body, &exit.encode());
                put_bundle(&mut body, &credit.encode());
                let sig: [u8; 64] = binding.into();
                body.extend_from_slice(&sig);
            }
            Body::Payment(bundle) => put_bundle(&mut body, &native::codec::encode(bundle)?),
        }
        if HEADER.len() + 4 + body.len() > MAX_TRANSACTION_BYTES {
            return Err(Status::Limit);
        }
        let mut frame = HEADER.to_vec();
        frame.extend_from_slice(&(body.len() as u32).to_le_bytes());
        frame.extend_from_slice(&body);
        Ok(frame)
    }

    pub fn txid(&self) -> Result<[u8; 32], Status> {
        Ok(Sha256::digest(Sha256::digest(self.encode()?)).into())
    }

    pub fn verify_authorizations(&self, chain: ChainDomain) -> Result<(), Status> {
        match &self.body {
            Body::Migration {
                exit,
                credit,
                binding,
            } => {
                let a = exit::leg::effect(exit.anchor, &exit.actions);
                let b = native::leg::effect(credit.anchor, &credit.actions);
                let digest = signing_digest(chain, self.fee, Some(a), b);
                let key = migration_binding_key(exit, credit, self.fee)?;
                key.verify(&digest, binding)
                    .map_err(|_| Status::BindingSignature)?;
                exit.verify(&digest)?;
                credit.verify(&digest)
            }
            Body::Payment(bundle) => {
                let effect = bundle
                    .commitment(candidate::bundle::TxVersion::V5)
                    .map_err(|_| Status::Format)?
                    .into();
                native::codec::verify(bundle, &signing_digest(chain, self.fee, None, effect))
            }
        }
    }

    pub fn fee(&self) -> u64 {
        self.fee
    }

    pub fn new_actions(&self) -> &nonempty::NonEmpty<NewAction> {
        match &self.body {
            Body::Migration { credit, .. } => &credit.actions,
            Body::Payment(b) => b.actions(),
        }
    }
}

/// Both circuits constrain their action commitments against the same Dinero V and R.
/// The verification key is the sum of every action commitment minus the public fee times V.
fn migration_binding_key(
    exit: &exit::leg::Leg,
    credit: &native::leg::Leg,
    fee: u64,
) -> Result<
    candidate::primitives::redpallas::VerificationKey<candidate::primitives::redpallas::Binding>,
    Status,
> {
    use candidate::value::{NoteValue, ValueCommitTrapdoor, ValueCommitment};
    use group::{Group, GroupEncoding};
    use pasta_curves::pallas;
    let public_fee = ValueCommitment::derive(
        NoteValue::from_raw(fee) - NoteValue::ZERO,
        ValueCommitTrapdoor::from_bytes([0; 32]).unwrap(),
    );
    let mut total = -pallas::Point::from_bytes(&public_fee.to_bytes()).unwrap();
    for cv in exit
        .actions
        .iter()
        .map(|a| a.cv_net().to_bytes())
        .chain(credit.actions.iter().map(|a| a.cv_net().to_bytes()))
    {
        total += pallas::Point::from_bytes(&cv).unwrap(); // Each typed commitment has already been decoded.
    }
    if bool::from(total.is_identity()) {
        return Err(Status::BindingSignature);
    }
    total
        .to_bytes()
        .try_into()
        .map_err(|_| Status::BindingSignature)
}

#[cfg(test)]
mod tests;
