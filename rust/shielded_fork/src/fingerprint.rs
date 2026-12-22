//! Check the exact pinned circuit keys before the runtime accepts a private frame.
use crate::Status;
use sha2::{Digest, Sha256};
use std::sync::OnceLock;

const EXPECTED: [&str; 3] = [
    "e51a737b95b741a323c65b94745429f95bbbc13643198a0a7e985573bd7bcf6e",
    "54fda8af4ff49013866794b4772f5ddd806471caaafc5dde8a43524bafdc9894",
    "7f57ef289a0d4bba0d2159d3d2f557773976a23a398c797e68b8616240fa12c4",
];
static VERIFIED: OnceLock<bool> = OnceLock::new();

macro_rules! vk_fingerprint {
    ($suite:ident, $halo:ident) => {{
        use incrementalmerkletree::Hashable;
        use pasta_curves::{pallas, vesta};
        use $suite::{
            builder::SpendInfo,
            bundle::BundleVersion,
            circuit::Circuit,
            keys::{FullViewingKey, Scope, SpendingKey},
            note::{NoteVersion, RandomSeed, Rho},
            tree::{MerkleHashOrchard, MerklePath},
            value::{NoteValue, ValueCommitTrapdoor},
            Note,
        };
        let sk = SpendingKey::from_bytes([7; 32]).unwrap();
        let fvk = FullViewingKey::from(&sk);
        let addr = fvk.address_at(0u32, Scope::External);
        let note = |rho| {
            Note::from_parts(
                addr,
                NoteValue::from_raw(1),
                rho,
                RandomSeed::from_bytes([1; 32], &rho).unwrap(),
                NoteVersion::V2,
            )
            .unwrap()
        };
        let input = note(Rho::from_bytes(&[0; 32]).unwrap());
        let output = note(Rho::from_bytes(&input.nullifier(&fvk).to_bytes()).unwrap());
        let path = MerklePath::from_parts(
            0,
            std::array::from_fn(|l| MerkleHashOrchard::empty_root((l as u8).into())),
        );
        let circuit = Circuit::from_action_context(
            SpendInfo::new(fvk, input, path).unwrap(),
            output,
            pallas::Scalar::one(),
            ValueCommitTrapdoor::from_bytes([0; 32]).unwrap(),
            BundleVersion::orchard_v2().circuit_version(),
        )
        .unwrap();
        let params = $halo::poly::commitment::Params::<vesta::Affine>::new(11);
        let vk = $halo::plonk::keygen_vk(&params, &circuit).unwrap();
        format!("{:x}", Sha256::digest(format!("{:#?}\n", vk.pinned()).as_bytes()))
    }};
}

pub(crate) fn actual() -> [String; 3] {
    [
        vk_fingerprint!(orchard, halo2_proofs),
        vk_fingerprint!(exit_orchard, dinero_halo2),
        vk_fingerprint!(dinero_orchard, dinero_halo2),
    ]
}

pub(crate) fn check() -> Result<(), Status> {
    if *VERIFIED.get_or_init(|| actual() == EXPECTED) {
        Ok(())
    } else {
        // A key mismatch is a local build fault, never an invalid peer block.
        Err(Status::Panic)
    }
}
