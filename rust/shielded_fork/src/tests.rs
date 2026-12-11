use super::*;
use incrementalmerkletree::Hashable;
use rand::{rngs::StdRng, SeedableRng};

const FUNDING: &[u8] =
    include_bytes!("../../orchard_backend/tests/fixtures/combined-shield.bundle");
const FUNDING_DIGEST: &[u8; 32] =
    include_bytes!("../../orchard_backend/tests/fixtures/combined-shield.digest");
const PUBLIC_SEED: [u8; 32] = [0x42; 32]; // Synthetic wallet test vector.

pub(super) fn domain() -> ChainDomain {
    let mut genesis = [0; 32];
    hex::decode_to_slice(
        "6fb72815ae47a082ff3b0f45246c928888c0d00ef43f232c7ef2ab361c000000",
        &mut genesis,
    )
    .unwrap();
    ChainDomain {
        network: Network::Regtest,
        genesis,
        upgrade: u32::from_le_bytes(*b"DN02"),
    }
}

pub(super) fn funding() -> (
    orchard::keys::SpendingKey,
    orchard::Note,
    orchard::tree::MerklePath,
) {
    use orchard::{keys::*, tree::*};
    let key = SpendingKey::from_bytes([7; 32]).unwrap();
    let fvk = FullViewingKey::from(&key);
    let bundle = legacy::codec::decode(FUNDING).unwrap();
    legacy::codec::verify(&bundle, FUNDING_DIGEST).unwrap();
    assert_eq!(legacy::codec::encode(&bundle).unwrap(), FUNDING);
    let (index, _, note, _, _) = bundle
        .decrypt_outputs_with_keys(&[fvk.to_ivk(Scope::External)])
        .pop()
        .unwrap();
    assert_eq!(bundle.actions().len(), 2);
    let path = MerklePath::from_parts(
        index as u32,
        std::array::from_fn(|level| {
            if level == 0 {
                MerkleHashOrchard::from_cmx(bundle.actions()[1 - index].cmx())
            } else {
                MerkleHashOrchard::empty_root((level as u8).into())
            }
        }),
    );
    assert_eq!(note.value().inner(), 5000);
    assert_eq!(
        path.root(note.commitment().into()).to_bytes(),
        *include_bytes!("../../orchard_backend/tests/fixtures/combined-spend.anchor")
    );
    (key, note, path)
}

#[test]
fn migrate_existing_note_and_spend_restored_credit() {
    let chain = domain();
    let (sk, note, path) = funding();
    let new_key = wallet::spending_key(&PUBLIC_SEED, 0).unwrap();
    let receiver = wallet::receive_address(&new_key, 0);
    let mut rng = StdRng::from_seed([0x51; 32]); // Public fixture only.
    let migration =
        wallet::migrate(chain, &sk, &[(note, path.clone())], receiver, 100, &mut rng).unwrap();
    let bytes = migration.encode().unwrap();
    let migration = Transaction::decode(&bytes).unwrap();
    assert_eq!(migration.encode().unwrap(), bytes);
    migration.verify_authorizations(chain).unwrap();
    let restored = wallet::spending_key(&PUBLIC_SEED, 0).unwrap();
    let fvk = candidate::keys::FullViewingKey::from(&restored);
    let found = wallet::scan(&migration, &fvk);
    assert_eq!(found.len(), 1);
    let (index, received) = &found[0];
    assert_eq!(received.value().inner(), 4900);
    assert_eq!(migration.new_actions().len(), 2);
    let witness = two_action_witness(&migration, *index);
    let recipient_key = wallet::spending_key(&[0x22; 32], 0).unwrap();
    let recipient = wallet::receive_address(&recipient_key, 2);
    let pay = wallet::pay(
        chain,
        &restored,
        &[(*received, witness)],
        &[(recipient, 4800)],
        100,
        &mut rng,
    )
    .unwrap();
    let pay = Transaction::decode(&pay.encode().unwrap()).unwrap();
    pay.verify_authorizations(chain).unwrap();
    let recipient_fvk = candidate::keys::FullViewingKey::from(&recipient_key);
    assert_eq!(
        wallet::scan(&pay, &recipient_fvk)[0].1.value().inner(),
        4800
    );
    assert!(wallet::scan(&migration, &recipient_fvk).is_empty());
}

fn two_action_witness(tx: &Transaction, index: usize) -> candidate::tree::MerklePath {
    assert_eq!(tx.new_actions().len(), 2);
    candidate::tree::MerklePath::from_parts(
        index as u32,
        std::array::from_fn(|level| {
            if level == 0 {
                candidate::tree::MerkleHashOrchard::from_cmx(tx.new_actions()[1 - index].cmx())
            } else {
                candidate::tree::MerkleHashOrchard::empty_root((level as u8).into())
            }
        }),
    )
}

#[test]
fn entire_note_withdrawal_binds_the_destination_and_debits_the_reserve() {
    let migration = Transaction::decode(MIGRATION).unwrap();
    let key = wallet::spending_key(&PUBLIC_SEED, 0).unwrap();
    let fvk = candidate::keys::FullViewingKey::from(&key);
    let (index, note) = wallet::scan(&migration, &fvk).pop().unwrap();
    let mut script = vec![0, 20];
    script.extend([0x97; 20]);
    let payout = Payout::new(4800, &script).unwrap();
    let tx = wallet::spend(
        domain(),
        &key,
        &[(note, two_action_witness(&migration, index))],
        &[],
        100,
        Some(payout),
        &mut StdRng::from_seed([0x71; 32]),
    )
    .unwrap();
    let bytes = tx.encode().unwrap();
    assert!(wallet::scan(&tx, &fvk)
        .iter()
        .all(|(_, n)| n.value().inner() == 0));
    let original = || Transaction::decode(&bytes).unwrap();
    original().verify_authorizations(domain()).unwrap();
    let mut redirected = bytes.clone();
    redirected[19 + 1 + 8 + 8 + 4 + 2] ^= 1;
    assert!(Transaction::decode(&redirected)
        .unwrap()
        .verify_authorizations(domain())
        .is_err());

    let mut state = parent_state(snapshot());
    state.connect(state.tip(), [1; 32], &[migration]).unwrap();
    assert_eq!(
        state.connect(state.tip(), [2; 32], &[original()]),
        Err(state::ConnectError::Inactive)
    );
    state.connect(state.tip(), [2; 32], &[]).unwrap();
    assert_eq!(state.connect(state.tip(), [3; 32], &[original()]), Ok(100));
    assert_eq!(state.shielded_supply(), 0);
    state.disconnect(state.tip()).unwrap();
    assert_eq!(state.shielded_supply(), 4900);
}

// Pin the exact same VK representation as the Dinero qualification workflow.
// Only the witness-independent circuit shape enters this key-generation probe.
macro_rules! vk_fingerprint {
    ($suite:ident, $halo:ident) => {{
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
        hex::encode(Sha256::digest(format!("{:#?}\n", vk.pinned()).as_bytes()))
    }};
}

#[test]
fn migration_verifier_fingerprints() {
    let legacy_vk = vk_fingerprint!(orchard, halo2_proofs);
    let candidate_vk = vk_fingerprint!(dinero_orchard, dinero_halo2);
    let exit_vk = vk_fingerprint!(exit_orchard, dinero_halo2);
    assert_eq!(
        exit_vk,
        "54fda8af4ff49013866794b4772f5ddd806471caaafc5dde8a43524bafdc9894"
    );
    assert_eq!(
        legacy_vk,
        "e51a737b95b741a323c65b94745429f95bbbc13643198a0a7e985573bd7bcf6e"
    );
    assert_eq!(
        candidate_vk,
        "7f57ef289a0d4bba0d2159d3d2f557773976a23a398c797e68b8616240fa12c4"
    );
}

#[test]
fn fingerprints_and_receivers() {
    let old =
        orchard::keys::SpendingKey::from_zip32_seed(&PUBLIC_SEED, 1448, zip32::AccountId::ZERO)
            .unwrap();
    let old_fvk = orchard::keys::FullViewingKey::from(&old);
    let new = wallet::spending_key(&PUBLIC_SEED, 0).unwrap();
    let new_fvk = candidate::keys::FullViewingKey::from(&new);
    let receiver = wallet::receive_address(&new, 0);
    let address = wallet::encode_address(receiver, Network::Regtest);
    assert_ne!(old.to_bytes(), new.to_bytes());
    assert_ne!(old_fvk.to_bytes(), new_fvk.to_bytes());
    assert_ne!(
        old_fvk
            .address_at(0u32, orchard::keys::Scope::External)
            .to_raw_address_bytes(),
        receiver.to_raw_address_bytes()
    );
    assert_ne!(
        orchard::Anchor::empty_tree().to_bytes(),
        candidate::Anchor::empty_tree().to_bytes()
    );
    assert_eq!(
        wallet::decode_address(&address, Network::Regtest).unwrap(),
        receiver
    );
    assert!(wallet::decode_address(&address, Network::Main).is_err());
    assert_eq!(
        hex::encode(candidate::Anchor::empty_tree().to_bytes()),
        "bd1fcae06a93064c719d84ef4e7e903af0df02400cd439d53118aeab1d270d09"
    );
    assert_eq!(
        address,
        "rdinsh1qfcweff9rgr7xzpfl9zmqmadq60nlqsuqzzza0xuawd47k0yhqwrdemrt37wxkmvgvlq4rc332mgh"
    );
}

const MIGRATION: &[u8] = include_bytes!("../tests/vectors/migration.bin");
const PAYMENT: &[u8] = include_bytes!("../tests/vectors/payment.bin");

#[test]
fn frozen_transactions_require_exact_framing_amounts_and_domains() {
    let tx = Transaction::decode(MIGRATION).unwrap();
    assert_eq!(tx.encode().unwrap(), MIGRATION);
    assert_eq!(
        hex::encode(tx.txid().unwrap()),
        "785b29a59f8346589ea60f6634359ba0c3241ef596c9eee65d0140a3cc224c57"
    );
    assert_eq!(
        hex::encode(Transaction::decode(PAYMENT).unwrap().txid().unwrap()),
        "92a41c216cdc3bc374254d66f1631b9a0bc29385a894efcf6714c56d5e91e6cd"
    );
    let chain = domain();
    for foreign in [
        ChainDomain {
            network: Network::Main,
            ..chain
        },
        ChainDomain {
            upgrade: chain.upgrade + 1,
            ..chain
        },
        ChainDomain {
            genesis: [0; 32],
            ..chain
        },
    ] {
        assert!(matches!(
            tx.verify_authorizations(foreign),
            Err(Status::BindingSignature)
        ));
    }
    for end in 0..MIGRATION.len() {
        assert!(Transaction::decode(&MIGRATION[..end]).is_err());
    }
    let mut trailing = MIGRATION.to_vec();
    trailing.push(0);
    assert!(matches!(
        Transaction::decode(&trailing),
        Err(Status::TrailingBytes)
    ));
    for (offset, replacement) in [
        (HEADER.len() - 1, 1),
        (HEADER.len() + 4, Kind::Payment as u8),
        (HEADER.len() + 4, 0),
    ] {
        let mut bytes = MIGRATION.to_vec();
        bytes[offset] = replacement;
        assert!(Transaction::decode(&bytes).is_err());
    }
    assert!(
        Transaction::decode(include_bytes!("../tests/vectors/public-total-rejected.bin")).is_err()
    );
    // The fee has changed, but the wire shape remains a valid private migration.
    let mut changed_fee = MIGRATION.to_vec();
    changed_fee[HEADER.len() + 5] += 1;
    assert!(Transaction::decode(&changed_fee)
        .unwrap()
        .verify_authorizations(chain)
        .is_err());
    let mut relabeled = include_bytes!("../tests/vectors/public-total-rejected.bin").to_vec();
    relabeled[..HEADER.len()].copy_from_slice(HEADER);
    assert!(Transaction::decode(&relabeled).is_err());
    let oversized = vec![0; MAX_TRANSACTION_BYTES + 1];
    assert!(matches!(
        Transaction::decode(&oversized),
        Err(Status::Limit)
    ));
}

#[test]
fn each_migration_leg_requires_its_own_circuit_and_role() {
    let tx = Transaction::decode(MIGRATION).unwrap();
    let Body::Migration { exit, credit, .. } = &tx.body else {
        panic!()
    };
    let mut exit_bytes = exit.encode();
    let mut credit_bytes = credit.encode();
    assert!(native::leg::Leg::decode(&exit_bytes).is_err());
    assert!(exit::leg::Leg::decode(&credit_bytes).is_err());
    exit_bytes[..8].copy_from_slice(b"DNMCRED1");
    credit_bytes[..8].copy_from_slice(b"DNMEXIT1");
    let digest = signing_digest(
        domain(),
        tx.fee,
        Intent::Migration(exit::leg::effect(exit.anchor, &exit.actions)),
        native::leg::effect(credit.anchor, &credit.actions),
    );
    assert!(native::leg::Leg::decode(&exit_bytes)
        .unwrap()
        .verify(&digest)
        .is_err());
    assert!(exit::leg::Leg::decode(&credit_bytes)
        .unwrap()
        .verify(&digest)
        .is_err());
    assert_eq!(
        hex::encode(digest),
        "8f2a28607896044706c07198d2121040b4267361076db309bfde05b258e11702"
    );
}

#[test]
fn migration_fee_equation_with_fixed_message() {
    let tx = Transaction::decode(MIGRATION).unwrap();
    let digest = tx.digest(domain()).unwrap();
    let Body::Migration {
        exit,
        credit,
        binding,
    } = &tx.body
    else {
        panic!("expected a migration");
    };
    // Both role-specific proofs and all spend signatures are genuine for this message.
    exit.verify(&digest).unwrap();
    credit.verify(&digest).unwrap();
    migration_binding_key(exit, credit, tx.fee)
        .unwrap()
        .verify(&digest, binding)
        .unwrap();
    for wrong_fee in [0, tx.fee - 1, tx.fee + 1, MAX_MONEY] {
        assert!(
            migration_binding_key(exit, credit, wrong_fee)
                .unwrap()
                .verify(&digest, binding)
                .is_err(),
            "fee {wrong_fee} verified for the original message"
        );
    }
}

#[test]
fn migration_value_bases_agree_across_roles() {
    use candidate::{primitives::redpallas, value as native_value};
    use exit_orchard::value as exit_value;
    use group::{ff::PrimeField, Group, GroupEncoding};
    use pasta_curves::{arithmetic::CurveExt, pallas};

    let hash = pallas::Point::hash_to_curve("dinero:v2:value");
    let v = hash(b"v");
    let r = hash(b"r");
    assert!(!bool::from(v.is_identity()) && !bool::from(r.is_identity()));
    assert_ne!(v, r);
    let one = pallas::Scalar::one().to_repr();
    let bsk = redpallas::SigningKey::<redpallas::Binding>::try_from(one).unwrap();
    let binding_base: [u8; 32] = (&redpallas::VerificationKey::from(&bsk)).into();
    assert_eq!(binding_base, r.to_bytes());

    for (spent, received, blind) in [
        (0, 0, 1),
        (1, 0, 0),
        (0, 1, 0),
        (u64::MAX, 0, 7),
        (0, u64::MAX, 11),
    ] {
        let blind = pallas::Scalar::from(blind as u64);
        let expected =
            v * (pallas::Scalar::from(spent) - pallas::Scalar::from(received)) + r * blind;
        let exit = exit_value::ValueCommitment::derive(
            exit_value::NoteValue::from_raw(spent) - exit_value::NoteValue::from_raw(received),
            exit_value::ValueCommitTrapdoor::from_bytes(blind.to_repr()).unwrap(),
        );
        let native = native_value::ValueCommitment::derive(
            native_value::NoteValue::from_raw(spent) - native_value::NoteValue::from_raw(received),
            native_value::ValueCommitTrapdoor::from_bytes(blind.to_repr()).unwrap(),
        );
        assert_eq!(exit.to_bytes(), expected.to_bytes());
        assert_eq!(native.to_bytes(), expected.to_bytes());
    }
}

fn parent_state(snapshot: state::LegacySnapshot) -> state::ForkState {
    let tip = state::Tip {
        height: 9,
        hash: [9; 32],
    };
    let rules = state::Rules::regtest(domain(), 10).unwrap();
    state::ForkState::from_activation_parent(rules, tip, snapshot).unwrap()
}

fn snapshot() -> state::LegacySnapshot {
    state::LegacySnapshot {
        balance: 5000,
        anchors: [*include_bytes!(
            "../../orchard_backend/tests/fixtures/combined-spend.anchor"
        )]
        .into(),
        nullifiers: Default::default(),
    }
}

#[test]
fn funded_blocks_reject_replays_and_disconnect_atomically() {
    use state::ConnectError::*;
    let migration = || Transaction::decode(MIGRATION).unwrap();
    let payment = || Transaction::decode(PAYMENT).unwrap();
    let mut state = parent_state(snapshot());
    let parent = state.tip();
    let empty_root = state.root();
    let first = [1; 32];
    let second = [2; 32];
    assert_eq!(
        state.connect(parent, first, &[payment()]),
        Err(UnknownAnchor)
    );
    assert_eq!(
        state.connect(parent, first, &[migration(), migration()]),
        Err(SpentNullifier)
    );
    assert_eq!(
        (state.tip(), state.shielded_supply(), state.root()),
        (parent, 5000, empty_root)
    );
    assert_eq!(state.connect(parent, first, &[migration()]), Ok(100));
    let funded = state.root();
    assert_ne!(funded, empty_root);
    let Body::Spend(spend, None) = payment().body else {
        panic!()
    };
    assert_eq!(funded, spend.anchor().to_bytes());
    assert_eq!(state.shielded_supply(), 4900);
    assert_eq!(
        state.connect(state.tip(), second, &[migration()]),
        Err(SpentNullifier)
    );
    assert_eq!(
        state.connect(parent, second, &[payment()]),
        Err(WrongParent)
    );
    assert_eq!(state.connect(state.tip(), second, &[payment()]), Ok(100));
    assert_eq!(state.shielded_supply(), 4800);
    assert_eq!(
        state.connect(state.tip(), [3; 32], &[payment()]),
        Err(SpentNullifier)
    );
    assert_eq!(state.disconnect(parent), Err(WrongParent));
    state.disconnect(state.tip()).unwrap();
    assert_eq!((state.shielded_supply(), state.root()), (4900, funded));
    state.disconnect(state.tip()).unwrap();
    assert_eq!(
        (state.tip(), state.shielded_supply(), state.root()),
        (parent, 5000, empty_root)
    );
    assert_eq!(
        state.connect(parent, [3; 32], &[payment()]),
        Err(UnknownAnchor)
    );
    assert_eq!(state.connect(parent, [4; 32], &[migration()]), Ok(100));
}

#[test]
fn activation_and_historical_state_are_required() {
    use state::{ConnectError::*, Rules};
    let rules = Rules::regtest(domain(), 10).unwrap();
    assert!(!rules.active(9) && rules.active(10));
    let main = ChainDomain {
        network: Network::Main,
        ..domain()
    };
    assert!(!Rules::disabled(main).active(u32::MAX));
    assert!(matches!(Rules::regtest(main, 10), Err(Inactive)));
    assert!(matches!(
        state::ForkState::from_activation_parent(
            rules,
            state::Tip {
                height: 8,
                hash: [8; 32]
            },
            snapshot()
        ),
        Err(Inactive)
    ));
}

#[test]
fn migration_requires_unspent_historical_notes_and_a_funded_parent() {
    use state::ConnectError::*;
    let tx = Transaction::decode(MIGRATION).unwrap();
    let mut old_state = snapshot();
    old_state.nullifiers.insert(*include_bytes!(
        "../../orchard_backend/tests/fixtures/combined-spend.note-nullifier"
    ));
    let mut state = parent_state(old_state);
    assert_eq!(
        state.connect(state.tip(), [1; 32], std::slice::from_ref(&tx)),
        Err(SpentNullifier)
    );
    let mut missing = snapshot();
    missing.anchors.clear();
    let mut state = parent_state(missing);
    assert_eq!(
        state.connect(state.tip(), [1; 32], std::slice::from_ref(&tx)),
        Err(UnknownAnchor)
    );
    let mut too_small = snapshot();
    too_small.balance = tx.fee() - 1;
    let mut state = parent_state(too_small);
    assert_eq!(state.connect(state.tip(), [1; 32], &[tx]), Err(Supply));
}

#[test]
fn corrupt_authorization_in_either_leg_rejects_the_complete_migration() {
    let old_len_offset = HEADER.len() + 4 + 1 + 8;
    let old_start = old_len_offset + 4;
    let old_len =
        u32::from_le_bytes(MIGRATION[old_len_offset..old_start].try_into().unwrap()) as usize;
    let mut bad_old = MIGRATION.to_vec();
    bad_old[old_start + old_len - 1] ^= 0x01;
    let mut bad_new = MIGRATION.to_vec();
    bad_new[MIGRATION.len() - 64 - 1] ^= 1;
    let mut bad_binding = MIGRATION.to_vec();
    *bad_binding.last_mut().unwrap() ^= 1;
    for (bytes, error) in [
        (bad_old, Status::Proof),
        (bad_new, Status::Proof),
        (bad_binding, Status::BindingSignature),
    ] {
        let tx = Transaction::decode(&bytes).unwrap();
        let mut state = parent_state(snapshot());
        let parent = state.tip();
        assert_eq!(
            state.connect(parent, [1; 32], &[tx]),
            Err(state::ConnectError::InvalidBundle(error))
        );
        assert_eq!((state.tip(), state.shielded_supply()), (parent, 5000));
    }
}

#[test]
fn different_migration_amounts_have_the_same_public_fields_and_reserve_delta() {
    use orchard::{keys::*, tree::*};
    let first = Transaction::decode(MIGRATION).unwrap();
    let old_key = SpendingKey::from_zip32_seed(&[0x31; 32], 1448, zip32::AccountId::ZERO).unwrap();
    let fvk = FullViewingKey::from(&old_key);
    let source = legacy::codec::decode(include_bytes!("../tests/vectors/hd-funding.bin")).unwrap();
    legacy::codec::verify(&source, &[0x7c; 32]).unwrap();
    let (idx, _, note, _, _) = source
        .decrypt_outputs_with_keys(&[fvk.to_ivk(Scope::External)])
        .pop()
        .unwrap();
    let witness = MerklePath::from_parts(
        idx as u32,
        std::array::from_fn(|l| {
            if l == 0 {
                MerkleHashOrchard::from_cmx(source.actions()[1 - idx].cmx())
            } else {
                MerkleHashOrchard::empty_root((l as u8).into())
            }
        }),
    );
    let destination = wallet::spending_key(&PUBLIC_SEED, 0).unwrap();
    let mut rng = StdRng::from_seed([0x25; 32]);
    let second = wallet::migrate(
        domain(),
        &old_key,
        &[(note, witness.clone())],
        wallet::receive_address(&destination, 0),
        100,
        &mut rng,
    )
    .unwrap();
    let viewing = candidate::keys::FullViewingKey::from(&destination);
    assert_eq!(wallet::scan(&first, &viewing)[0].1.value().inner(), 4900);
    assert_eq!(wallet::scan(&second, &viewing)[0].1.value().inner(), 7000);
    assert_eq!(
        first.encode().unwrap().len(),
        second.encode().unwrap().len()
    );
    for tx in [first, second] {
        let mut old = snapshot();
        old.balance = 12_100; // Both historical notes are present in either parent.
        old.anchors
            .insert(witness.root(note.commitment().into()).to_bytes());
        let mut state = parent_state(old);
        assert_eq!(state.connect(state.tip(), [1; 32], &[tx]), Ok(100));
        assert_eq!(state.shielded_supply(), 12_000);
    }
}
