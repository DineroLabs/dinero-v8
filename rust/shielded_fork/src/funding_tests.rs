use super::*;
use crate::funding::{Coin, Funding, Input, Public};
use crate::funding_plan::FundingPlan;
use crate::tests::domain;
use candidate::keys::FullViewingKey;

const SEED: [u8; 32] = [0x42; 32]; // Synthetic wallet test vector.
const VECTOR: &[u8] = include_bytes!("../tests/vectors/funding.bin");
/// Frozen from the vector: kind, fee, two inputs, one change output, lock time, bundle.
const FEE: u64 = 100;
const DEPOSIT: u64 = 7_000;
const CHANGE: u64 = 900;
// Both reproduced by tests/check_wire.py from the public bytes alone.
const TXID: &str = "e4788e1c8b6a6916d4b5b99e6d54d69cd25b0501095a74b691127ca9c26328aa";
const DIGEST: &str = "dd336ab9630a426e8faf4dfc9f9266cc57d8de7c33fa4838881e3b12ac73f0c6";

fn coins() -> Vec<Coin> {
    let p2wpkh = [vec![0, 20], vec![0x97; 20]].concat();
    let taproot = [vec![0x51, 32], vec![0x65; 32]].concat();
    vec![
        Coin {
            txid: [0x11; 32],
            vout: 3,
            sequence: u32::MAX,
            amount: 5_000,
            script: p2wpkh,
        },
        Coin {
            txid: [0x22; 32],
            vout: 0,
            sequence: u32::MAX,
            amount: 3_000,
            script: taproot,
        },
    ]
}

fn inputs(coins: &[Coin]) -> Vec<Input> {
    let row = |(i, coin): (usize, &Coin)| Input {
        txid: coin.txid,
        vout: coin.vout,
        sequence: coin.sequence,
        witness: vec![vec![i as u8; 64]],
    };
    coins.iter().enumerate().map(row).collect()
}

fn change() -> Payout {
    Payout::new(CHANGE, &[vec![0x51, 32], vec![0x33; 32]].concat()).unwrap()
}

fn key() -> FullViewingKey {
    FullViewingKey::from(&wallet::spending_key(&SEED, 0).unwrap())
}

fn receiver() -> candidate::Address {
    wallet::receive_address(&wallet::spending_key(&SEED, 0).unwrap(), 0)
}

fn plan(amount: u64) -> FundingPlan {
    FundingPlan::new(&key(), &[(amount, receiver(), [0; 512])], [0x77; 32]).unwrap()
}

/// Signs whatever digest the caller gives, as a hostile wallet could.
fn signed(amount: u64, digest: [u8; 32]) -> NativeBundle {
    plan(amount).prove(digest).unwrap()
}

fn digest_of(amount: u64, coins: &[Coin]) -> Result<[u8; 32], Status> {
    let change = change();
    let public = Public {
        coins,
        change: Some(&change),
        lock_time: 0,
    };
    let (balance, effect) = plan(amount).commitment();
    funding::digest(domain(), FEE, public, balance, effect)
}

fn transaction(coins: &[Coin]) -> Transaction {
    let bundle = signed(DEPOSIT, digest_of(DEPOSIT, coins).unwrap());
    let funding = Funding::new(inputs(coins), Some(change()), 0, bundle).unwrap();
    Transaction::funding(funding, FEE).unwrap()
}

#[test]
#[ignore = "writes the frozen vector; run only to replace it on purpose"]
fn write_funding_vector() {
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/vectors/funding.bin");
    std::fs::write(path, transaction(&coins()).encode().unwrap()).unwrap();
}

#[test]
fn frozen_funding_creates_one_owned_note_and_excludes_public_signatures_from_the_txid() {
    let tx = Transaction::decode(VECTOR).unwrap();
    assert_eq!(tx.encode().unwrap(), VECTOR);
    tx.verify_spending(domain(), &coins()).unwrap();
    assert_eq!(
        (tx.fee(), hex::encode(tx.txid().unwrap())),
        (FEE, TXID.into())
    );
    assert_eq!(
        hex::encode(tx.digest_spending(domain(), &coins()).unwrap()),
        DIGEST
    );
    let found = wallet::scan(&tx, &key());
    assert_eq!(found.len(), 1);
    assert_eq!(found[0].1.value().inner(), DEPOSIT);

    let Body::Funding(funding) = tx.body else {
        panic!()
    };
    let mut other = funding;
    other.inputs[0].witness = vec![vec![9; 71], vec![2; 33]];
    let other = Transaction::funding(other, FEE).unwrap();
    assert_ne!(other.encode().unwrap(), VECTOR);
    assert_eq!(hex::encode(other.txid().unwrap()), TXID);
    other.verify_spending(domain(), &coins()).unwrap();
}

#[test]
fn a_bundle_that_creates_one_una_too_much_is_refused_even_when_fully_signed() {
    for amount in [DEPOSIT + 1, DEPOSIT - 1] {
        assert_eq!(digest_of(amount, &coins()), Err(Status::BalanceMismatch));
        // Everything about this bundle verifies for its own message.
        let digest = [0x5a; 32];
        let bundle = signed(amount, digest);
        native::codec::verify(&bundle, &digest).unwrap();
        let funding = Funding::new(inputs(&coins()), Some(change()), 0, bundle).unwrap();
        let tx = Transaction::funding(funding, FEE).unwrap();
        assert_eq!(
            tx.verify_spending(domain(), &coins()),
            Err(Status::BalanceMismatch)
        );
        let mut state = state();
        assert_eq!(
            state.connect_spending(state.tip(), [1; 32], &[tx], &public()),
            Err(state::ConnectError::InvalidBundle(Status::BalanceMismatch))
        );
        assert_eq!(state.shielded_supply(), SUPPLY);
    }
}

#[test]
fn every_public_field_is_signed() {
    let tx = || Transaction::decode(VECTOR).unwrap();
    let refused = |tx: &Transaction, coins: &[Coin], chain: ChainDomain| {
        let status = tx.verify_spending(chain, coins).unwrap_err();
        assert!(
            matches!(status, Status::BindingSignature | Status::SpendSignature),
            "{status:?}"
        );
    };
    // The host's view of a coin. Amounts move together so that the sum still balances.
    let mut script = coins();
    script[0].script[5] ^= 1;
    refused(&tx(), &script, domain());
    let mut amounts = coins();
    amounts[0].amount += 1;
    amounts[1].amount -= 1;
    refused(&tx(), &amounts, domain());

    type Edit = fn(&mut Funding, &mut Vec<Coin>, &mut u64);
    let edits: [(&str, Edit); 7] = [
        ("outpoint", |f, c, _| {
            f.inputs[0].txid[0] ^= 1;
            c[0].txid[0] ^= 1;
        }),
        ("index", |f, c, _| {
            f.inputs[0].vout += 1;
            c[0].vout += 1;
        }),
        ("sequence", |f, c, _| {
            f.inputs[1].sequence -= 1;
            c[1].sequence -= 1;
        }),
        ("order", |f, c, _| {
            f.inputs.swap(0, 1);
            c.swap(0, 1);
        }),
        ("change script", |f, _, _| {
            f.change.as_mut().unwrap().script[9] ^= 1;
        }),
        ("change and fee", |f, _, fee| {
            f.change.as_mut().unwrap().amount -= 1;
            *fee += 1;
        }),
        ("lock time", |f, _, _| f.lock_time += 1),
    ];
    for (name, edit) in edits {
        let Body::Funding(mut funding) = tx().body else {
            panic!()
        };
        let (mut coins, mut fee) = (coins(), FEE);
        edit(&mut funding, &mut coins, &mut fee);
        let changed = Transaction::funding(funding, fee).unwrap();
        println!("{name}");
        refused(&changed, &coins, domain());
        let reread = Transaction::decode(&changed.encode().unwrap()).unwrap();
        refused(&reread, &coins, domain());
        assert_ne!(changed.txid().unwrap(), tx().txid().unwrap());
    }
    for chain in [
        ChainDomain {
            network: Network::Test,
            ..domain()
        },
        ChainDomain {
            upgrade: domain().upgrade + 1,
            ..domain()
        },
        ChainDomain {
            genesis: [0; 32],
            ..domain()
        },
    ] {
        refused(&tx(), &coins(), chain);
    }
    for broken in [
        &coins()[..1],
        &[coins()[1].clone(), coins()[0].clone()],
        &[],
    ] {
        assert_eq!(tx().verify_spending(domain(), broken), Err(Status::Format));
    }
}

#[test]
fn coinless_entry_points_refuse_funding_and_the_other_kinds_refuse_coins() {
    let tx = Transaction::decode(VECTOR).unwrap();
    assert_eq!(tx.verify_authorizations(domain()), Err(Status::Format));
    let chain = domain();
    let format = Status::Format as i32;
    let mut effects = crate::consensus::Effects::default();
    let mut payout = crate::consensus::PublicPayout {
        amount: 0,
        len: 0,
        script: [0; 34],
    };
    let mut digest = [0u8; 32];
    let (p, n) = (VECTOR.as_ptr(), VECTOR.len());
    unsafe {
        use crate::consensus::*;
        assert_eq!(dinero_shielded_v2_effect(p, n, &mut effects), format);
        assert_eq!(
            dinero_shielded_v2_effect_with_payout(p, n, &mut effects, &mut payout),
            format
        );
        for verify in [0, 1] {
            assert_eq!(
                dinero_shielded_v2_authorize(
                    p,
                    n,
                    2,
                    &chain.genesis,
                    chain.upgrade,
                    verify,
                    &mut digest
                ),
                format
            );
        }
    }
    assert_eq!(digest, [0; 32]);
    for bytes in [
        &include_bytes!("../tests/vectors/migration.bin")[..],
        &include_bytes!("../tests/vectors/payment.bin")[..],
    ] {
        let tx = Transaction::decode(bytes).unwrap();
        tx.verify_authorizations(chain).unwrap();
        assert_eq!(tx.verify_spending(chain, &coins()), Err(Status::Format));
    }
}

#[test]
fn malformed_funding_is_refused_before_any_proof_check() {
    for end in 0..VECTOR.len() {
        assert!(Transaction::decode(&VECTOR[..end]).is_err());
    }
    let bundle = || signed(DEPOSIT, [1; 32]);
    let build = |inputs, change| Funding::new(inputs, change, 0, bundle()).err();
    assert_eq!(build(vec![], None), Some(Status::Limit));
    let mut twice = inputs(&coins());
    twice[1] = twice[0].clone();
    assert_eq!(build(twice, None), Some(Status::Format));
    let mut coinbase = inputs(&coins());
    coinbase[0].txid = [0; 32];
    coinbase[0].vout = u32::MAX;
    assert_eq!(build(coinbase, None), Some(Status::Format));

    // Offsets in the frozen frame.
    let body = HEADER.len() + 4;
    let first_input = body + 1 + 8 + 4;
    let script_sig = first_input + 36;
    let mut bad = VECTOR.to_vec();
    bad[script_sig] = 1;
    assert!(Transaction::decode(&bad).is_err());
    let bundle_at = VECTOR.len() - native::codec::encode(&bundle()).unwrap().len();
    assert_eq!(&VECTOR[bundle_at..bundle_at + 8], b"DNORCH02");
    // Spends enabled; a zero and a positive balance; another anchor.
    let balance = bundle_at + 8 + 1 + 1 + 4;
    let mut spends = VECTOR.to_vec();
    spends[bundle_at + 9] = 3;
    let mut zero = VECTOR.to_vec();
    zero[balance..balance + 8].copy_from_slice(&0i64.to_le_bytes());
    let mut positive = VECTOR.to_vec();
    positive[balance..balance + 8].copy_from_slice(&(DEPOSIT as i64).to_le_bytes());
    let mut anchor = VECTOR.to_vec();
    anchor[balance + 8..balance + 40].copy_from_slice(&orchard::Anchor::empty_tree().to_bytes());
    for (bytes, status) in [
        (spends, Status::Format),
        (zero, Status::Money),
        (positive, Status::Money),
        (anchor, Status::Format),
    ] {
        assert_eq!(Transaction::decode(&bytes).err(), Some(status));
    }
    // The same bundle under another kind.
    for kind in [1, 2, 3] {
        let mut relabeled = VECTOR.to_vec();
        relabeled[body] = kind;
        assert!(Transaction::decode(&relabeled).is_err());
    }
}

const SUPPLY: u64 = 5_000;

fn state() -> state::ForkState {
    let rules = state::Rules::regtest(domain(), 10).unwrap();
    let tip = state::Tip {
        height: 9,
        hash: [9; 32],
    };
    let snapshot = state::LegacySnapshot {
        balance: SUPPLY,
        anchors: [*include_bytes!(
            "../../orchard_backend/tests/fixtures/combined-spend.anchor"
        )]
        .into(),
        nullifiers: Default::default(),
    };
    state::ForkState::from_activation_parent(rules, tip, snapshot).unwrap()
}

fn public() -> state::PublicCoins {
    coins()
        .into_iter()
        .map(|c| ((c.txid, c.vout), (c.amount, c.script)))
        .collect()
}

#[test]
fn the_first_fork_block_can_fund_the_pool_and_undo_it() {
    use state::ConnectError::*;
    let tx = || Transaction::decode(VECTOR).unwrap();
    let migration =
        || Transaction::decode(include_bytes!("../tests/vectors/migration.bin")).unwrap();
    let mut state = state();
    let (parent, empty) = (state.tip(), state.root());
    assert_eq!(state.connect(parent, [1; 32], &[tx()]), Err(UnknownCoin));
    let mut missing = public();
    missing.remove(&([0x22; 32], 0));
    assert_eq!(
        state.connect_spending(parent, [1; 32], &[tx()], &missing),
        Err(UnknownCoin)
    );
    assert_eq!(
        state.connect_spending(parent, [1; 32], &[tx(), tx()], &public()),
        Err(UnknownCoin)
    );
    assert_eq!((state.shielded_supply(), state.root()), (SUPPLY, empty));
    assert_eq!(
        state.connect_spending(parent, [1; 32], &[tx(), migration()], &public()),
        Ok(FEE + 100)
    );
    assert_eq!(state.shielded_supply(), SUPPLY + DEPOSIT - 100);
    // A replayed bundle repeats its nullifiers, whatever coins the host still offers.
    assert_eq!(
        state.connect_spending(state.tip(), [2; 32], &[tx()], &public()),
        Err(SpentNullifier)
    );
    state.disconnect(state.tip()).unwrap();
    assert_eq!(
        (state.tip(), state.shielded_supply(), state.root()),
        (parent, SUPPLY, empty)
    );
    assert_eq!(
        state.connect_spending(parent, [3; 32], &[tx()], &public()),
        Ok(FEE)
    );
    assert_eq!(state.shielded_supply(), SUPPLY + DEPOSIT);
}

#[test]
fn a_funded_note_can_be_spent_and_a_full_pool_refuses_more() {
    use candidate::tree::{MerkleHashOrchard, MerklePath};
    use incrementalmerkletree::Hashable;
    let tx = Transaction::decode(VECTOR).unwrap();
    let (index, note) = wallet::scan(&tx, &key()).pop().unwrap();
    let path = MerklePath::from_parts(
        index as u32,
        std::array::from_fn(|level| match level {
            0 => MerkleHashOrchard::from_cmx(tx.new_actions()[1 - index].cmx()),
            _ => MerkleHashOrchard::empty_root((level as u8).into()),
        }),
    );
    let payment = wallet::pay(
        domain(),
        &wallet::spending_key(&SEED, 0).unwrap(),
        &[(note, path)],
        &[(receiver(), DEPOSIT - 50, [0; 512])],
        50,
        &mut <rand::rngs::StdRng as rand::SeedableRng>::from_seed([0x13; 32]),
    )
    .unwrap();
    let mut state = state();
    state
        .connect_spending(state.tip(), [1; 32], &[tx], &public())
        .unwrap();
    assert_eq!(state.connect(state.tip(), [2; 32], &[payment]), Ok(50));
    assert_eq!(state.shielded_supply(), SUPPLY + DEPOSIT - 50);

    let rules = state::Rules::regtest(domain(), 10).unwrap();
    let tip = state::Tip {
        height: 9,
        hash: [9; 32],
    };
    let snapshot = state::LegacySnapshot {
        balance: MAX_MONEY - DEPOSIT + 1,
        anchors: Default::default(),
        nullifiers: Default::default(),
    };
    let mut full = state::ForkState::from_activation_parent(rules, tip, snapshot).unwrap();
    assert_eq!(
        full.connect_spending(
            tip,
            [1; 32],
            &[Transaction::decode(VECTOR).unwrap()],
            &public()
        ),
        Err(state::ConnectError::Supply)
    );
}

#[test]
fn a_saved_plan_rebuilds_the_same_bundle_and_only_for_its_owner() {
    let first = plan(DEPOSIT);
    let capsule = first.capsule().to_vec();
    let again = FundingPlan::restore(&key(), &capsule).unwrap();
    assert_eq!(first.commitment(), again.commitment());
    assert_eq!(again.capsule(), &capsule[..]);
    let other = FullViewingKey::from(&wallet::spending_key(&[0x43; 32], 0).unwrap());
    assert!(FundingPlan::restore(&other, &capsule).is_err());
    for at in [7, 104 + 1, 104 + 36, capsule.len() - 1] {
        let mut damaged = capsule.clone();
        damaged[at] ^= 1;
        assert!(FundingPlan::restore(&key(), &damaged).is_err(), "byte {at}");
    }
    assert!(FundingPlan::restore(&key(), &capsule[..capsule.len() - 1]).is_err());
    let fresh = FundingPlan::new(&key(), &[(DEPOSIT, receiver(), [0; 512])], [0x78; 32]).unwrap();
    assert_ne!(fresh.commitment(), first.commitment());
}
