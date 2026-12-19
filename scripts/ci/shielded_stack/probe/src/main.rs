use halo2_proofs::{
    plonk::{keygen_vk, ConstraintSystem, Error},
    poly::commitment::Params,
};
use incrementalmerkletree::Hashable;
use orchard::{
    builder::SpendInfo,
    bundle::BundleVersion,
    circuit::Circuit,
    keys::{FullViewingKey, Scope, SpendingKey},
    note::{NoteVersion, RandomSeed, Rho},
    pczt::ProverError,
    tree::{MerkleHashOrchard, MerklePath},
    value::{NoteValue, ValueCommitTrapdoor},
    Note,
};
use pasta_curves::{pallas, vesta};
use sha2::{Digest, Sha256};
use std::error::Error as _;

fn vk_fingerprint() {
    // Construct the selected circuit through its public builder API. Witness
    // values do not enter keygen. Use the serialization pinned by Orchard.
    const ORCHARD_K: u32 = 11;
    let sk = SpendingKey::from_bytes([7; 32]).unwrap();
    let fvk = FullViewingKey::from(&sk);
    let address = fvk.address_at(0u32, Scope::External);
    let note = |rho| {
        Note::from_parts(
            address,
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
        std::array::from_fn(|level| MerkleHashOrchard::empty_root((level as u8).into())),
    );
    let spend = SpendInfo::new(fvk, input, path).unwrap();
    let circuit = Circuit::from_action_context(
        spend,
        output,
        pallas::Scalar::from(1),
        ValueCommitTrapdoor::from_bytes([0; 32]).unwrap(),
        BundleVersion::orchard_v2().circuit_version(),
    )
    .unwrap();
    let vk = keygen_vk(&Params::<vesta::Affine>::new(ORCHARD_K), &circuit).unwrap();
    println!(
        "{:x}",
        Sha256::digest(format!("{:#?}\n", vk.pinned()).as_bytes())
    );
}

fn main() {
    let case = std::env::args().nth(1).expect("probe name");
    let fixed = match case.as_str() {
        "orchard" => {
            let error = ProverError::ProofFailed(Error::Synthesis);
            error
                .source()
                .and_then(|e| e.downcast_ref::<Error>())
                .is_some_and(|e| matches!(e, Error::Synthesis))
        }
        "halo2_proofs" => {
            let column = ConstraintSystem::<pallas::Base>::default().advice_column();
            Error::ColumnNotInPermutation(column.into())
                .to_string()
                .contains("meta.enable_equality")
        }
        "vk" => return vk_fingerprint(),
        _ => panic!("unknown probe"),
    };
    if !fixed {
        eprintln!("regression reproduced: {case}");
        std::process::exit(42);
    }
    println!("fixed: {case}");
}
