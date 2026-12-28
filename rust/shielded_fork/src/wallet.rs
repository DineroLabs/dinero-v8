//! Wallet construction shared by potential desktop and mobile consumers.
use super::{candidate, exit, native, signing_digest, ChainDomain, Network, Status, Transaction};
use crate::wire::{MAX_ACTIONS, MAX_MONEY};
use bech32::{primitives::decode::CheckedHrpstring, Bech32m, Hrp};
use rand::CryptoRng;
use std::sync::OnceLock;

pub(crate) const COIN_TYPE: u32 = 1448;
const RECEIVER_PROFILE: u8 = 2;
static OLD_KEY: OnceLock<exit_orchard::circuit::ProvingKey> = OnceLock::new();
static NEW_KEY: OnceLock<candidate::circuit::ProvingKey> = OnceLock::new();

fn hrp(network: Network) -> Hrp {
    Hrp::parse(match network {
        Network::Main => "dinsh",
        Network::Test => "tdinsh",
        Network::Regtest => "rdinsh",
    })
    .expect("static receiver HRP")
}

pub fn encode_address(receiver: candidate::Address, network: Network) -> String {
    let mut payload = [0u8; 44];
    payload[0] = RECEIVER_PROFILE;
    payload[1..].copy_from_slice(&receiver.to_raw_address_bytes());
    bech32::encode::<Bech32m>(hrp(network), &payload).expect("fixed size receiver")
}

pub fn decode_address(text: &str, network: Network) -> Result<candidate::Address, Status> {
    if text.len() > 90 {
        return Err(Status::Limit);
    }
    let parts = CheckedHrpstring::new::<Bech32m>(text).map_err(|_| Status::Encoding)?;
    if parts.hrp() != hrp(network) {
        return Err(Status::Format);
    }
    let data: Vec<_> = parts.byte_iter().collect();
    if data.len() != 44 || data[0] != RECEIVER_PROFILE {
        return Err(Status::Format);
    }
    let address = Option::from(candidate::Address::from_raw_address_bytes(
        data[1..].try_into().unwrap(),
    ))
    .ok_or(Status::Encoding)?;
    if encode_address(address, network) != text.to_ascii_lowercase() {
        return Err(Status::Encoding);
    }
    Ok(address)
}

/// Text form of an account's full viewing key, for an auditor. It shows every
/// payment of the account in this pool and cannot spend. Its own prefix keeps it
/// from being read as an address or as a key of the historical pool.
pub fn encode_viewing_key(key: &candidate::keys::FullViewingKey, network: Network) -> String {
    let prefix = Hrp::parse(&format!("{}view", hrp(network))).expect("static viewing key HRP");
    let mut payload = [0u8; 97];
    payload[0] = RECEIVER_PROFILE;
    payload[1..].copy_from_slice(&key.to_bytes());
    bech32::encode::<Bech32m>(prefix, &payload).expect("fixed size viewing key")
}

pub fn spending_key(seed: &[u8], account: u32) -> Result<candidate::keys::SpendingKey, Status> {
    if !(32..=252).contains(&seed.len()) {
        return Err(Status::Limit);
    }
    let account = dinero_zip32::AccountId::try_from(account).map_err(|_| Status::Limit)?;
    candidate::keys::SpendingKey::from_zip32_seed(seed, COIN_TYPE, account)
        .map_err(|_| Status::Encoding)
}

pub fn receive_address(key: &candidate::keys::SpendingKey, index: u32) -> candidate::Address {
    candidate::keys::FullViewingKey::from(key).address_at(index, candidate::keys::Scope::External)
}

/// A migration spends whole legacy notes. All recipients and any change use the new pool.
pub fn migrate(
    chain: ChainDomain,
    key: &orchard::keys::SpendingKey,
    notes: &[(orchard::Note, orchard::tree::MerklePath)],
    destination: candidate::Address,
    fee: u64,
    rng: &mut impl CryptoRng,
) -> Result<Transaction, Status> {
    if notes.is_empty() || notes.len() > MAX_ACTIONS {
        return Err(Status::Limit);
    }
    let exit_key = exit_orchard::keys::SpendingKey::from_bytes(*key.to_bytes()).unwrap();
    let fvk = exit_orchard::keys::FullViewingKey::from(&exit_key);
    let legacy_fvk = orchard::keys::FullViewingKey::from(key);
    let anchor_bytes = notes[0].1.root(notes[0].0.commitment().into()).to_bytes();
    let old_anchor = exit_orchard::Anchor::from_bytes(anchor_bytes).unwrap();
    let mut old = exit_orchard::builder::Builder::new(
        exit_orchard::builder::BundleType::DEFAULT,
        exit::BUNDLE_VERSION,
        exit_orchard::bundle::Flags::OUTPUTS_DISABLED,
        old_anchor,
    )
    .map_err(|_| Status::Format)?;
    let mut total = 0u64;
    let mut unique = std::collections::BTreeSet::new();
    for (historical, witness) in notes {
        let (note, path) = exit_witness(historical, witness)?;
        let nf = note.nullifier(&fvk).to_bytes();
        if nf != historical.nullifier(&legacy_fvk).to_bytes() {
            return Err(Status::Encoding);
        }
        if !unique.insert(nf) {
            return Err(Status::DuplicateNullifier);
        }
        total = total
            .checked_add(note.value().inner())
            .filter(|n| *n <= MAX_MONEY)
            .ok_or(Status::Money)?;
        old.add_spend(fvk.clone(), note, path)
            .map_err(|_| Status::Format)?;
    }
    let credit = total
        .checked_sub(fee)
        .filter(|n| *n > 0)
        .ok_or(Status::Money)?;
    let mut new = credit_builder()?;
    new.add_output(
        None,
        destination,
        candidate::value::NoteValue::from_raw(credit),
        [0; 512],
    )
    .map_err(|_| Status::Format)?;
    sign_migration(chain, fee, old, new, &exit_key, rng)
}

pub(super) fn credit_builder() -> Result<candidate::builder::Builder, Status> {
    candidate::builder::Builder::new(
        candidate::builder::BundleType::DEFAULT,
        native::BUNDLE_VERSION,
        candidate::bundle::Flags::SPENDS_DISABLED,
        candidate::Anchor::empty_tree(),
    )
    .map_err(|_| Status::Format)
}

fn sign_migration(
    chain: ChainDomain,
    fee: u64,
    old: exit_orchard::builder::Builder,
    new: candidate::builder::Builder,
    exit_key: &exit_orchard::keys::SpendingKey,
    rng: &mut impl CryptoRng,
) -> Result<Transaction, Status> {
    let (old, _) = old
        .build::<i64>(&mut *rng)
        .map_err(|_| Status::Format)?
        .ok_or(Status::Format)?;
    let (new, _) = new
        .build::<i64>(&mut *rng)
        .map_err(|_| Status::Format)?
        .ok_or(Status::Format)?;
    let old_effect = exit::leg::effect(*old.anchor(), old.actions());
    let new_effect = native::leg::effect(*new.anchor(), new.actions());
    let digest = signing_digest(chain, fee, super::Intent::Migration(old_effect), new_effect);
    use group::ff::PrimeField;
    use pasta_curves::pallas::Scalar;
    use zeroize::Zeroizing;
    let scalar = |share: Zeroizing<[u8; 32]>| Zeroizing::new(Scalar::from_repr(*share).unwrap());
    let old_share = scalar(Zeroizing::new(old.migration_binding_share().to_bytes()));
    let new_share = scalar(Zeroizing::new(new.migration_binding_share().to_bytes()));
    let sum = Zeroizing::new(*old_share + *new_share);
    let bsk = candidate::primitives::redpallas::SigningKey::<
        candidate::primitives::redpallas::Binding,
    >::try_from(sum.to_repr())
    .map_err(|_| Status::BindingSignature)?;
    let binding = bsk.sign(&mut *rng, &digest);
    let old_pk = OLD_KEY.get_or_init(|| {
        exit_orchard::circuit::ProvingKey::build(exit::BUNDLE_VERSION.circuit_version())
    });
    let old = old
        .create_proof(old_pk, &mut *rng)
        .map_err(|_| Status::Proof)?
        .apply_signatures(
            &mut *rng,
            digest,
            &[exit_orchard::keys::SpendAuthorizingKey::from(exit_key)],
        )
        .map_err(|_| Status::SpendSignature)?;
    let credit = native::leg::Leg::from_signed(authorize(new, digest, &[], rng)?)?;
    Transaction::migration(exit::leg::Leg::from_signed(old)?, credit, binding, fee)
}

pub(super) type CandidatePlan = candidate::Bundle<
    candidate::builder::InProgress<candidate::builder::Unproven, candidate::builder::Unauthorized>,
    i64,
>;

pub(super) fn authorize(
    plan: CandidatePlan,
    digest: [u8; 32],
    keys: &[candidate::keys::SpendAuthorizingKey],
    rng: &mut impl CryptoRng,
) -> Result<super::NativeBundle, Status> {
    let key = NEW_KEY.get_or_init(|| {
        candidate::circuit::ProvingKey::build(native::BUNDLE_VERSION.circuit_version())
    });
    plan.create_proof(key, &mut *rng)
        .map_err(|_| Status::Proof)?
        .apply_signatures(rng, digest, keys)
        .map_err(|_| Status::SpendSignature)
}

/// Constructs a private payment with recipient outputs and optional caller-selected change.
/// The exact sum of outputs plus fee must equal the input notes.
pub fn pay(
    chain: ChainDomain,
    key: &candidate::keys::SpendingKey,
    notes: &[(candidate::Note, candidate::tree::MerklePath)],
    outputs: &[(candidate::Address, u64, [u8; 512])],
    fee: u64,
    rng: &mut impl CryptoRng,
) -> Result<Transaction, Status> {
    spend(chain, key, notes, outputs, fee, None, rng)
}

pub(super) fn spend(
    chain: ChainDomain,
    key: &candidate::keys::SpendingKey,
    notes: &[(candidate::Note, candidate::tree::MerklePath)],
    outputs: &[(candidate::Address, u64, [u8; 512])],
    fee: u64,
    payout: Option<super::Payout>,
    rng: &mut impl CryptoRng,
) -> Result<Transaction, Status> {
    if notes.is_empty()
        || (outputs.is_empty() && payout.is_none())
        || notes.len().max(outputs.len()) > MAX_ACTIONS
    {
        return Err(Status::Limit);
    }
    let fvk = candidate::keys::FullViewingKey::from(key);
    let anchor = notes[0].1.root(notes[0].0.commitment().into());
    let mut builder = candidate::builder::Builder::new(
        candidate::builder::BundleType::DEFAULT,
        native::BUNDLE_VERSION,
        native::BUNDLE_VERSION.default_flags(),
        anchor,
    )
    .map_err(|_| Status::Format)?;
    let mut total = 0u64;
    let mut unique = std::collections::BTreeSet::new();
    for (note, witness) in notes {
        if !unique.insert(note.nullifier(&fvk).to_bytes()) {
            return Err(Status::DuplicateNullifier);
        }
        total = total
            .checked_add(note.value().inner())
            .filter(|n| *n <= MAX_MONEY)
            .ok_or(Status::Money)?;
        builder
            .add_spend(fvk.clone(), *note, witness.clone())
            .map_err(|_| Status::Format)?;
    }
    let mut required = fee
        .checked_add(payout.as_ref().map_or(0, |p| p.amount))
        .filter(|v| *v <= MAX_MONEY)
        .ok_or(Status::Money)?;
    let ovk = fvk.to_ovk(candidate::keys::Scope::External);
    for &(receiver, amount, memo) in outputs {
        if amount == 0 {
            return Err(Status::Money);
        }
        required = required
            .checked_add(amount)
            .filter(|n| *n <= MAX_MONEY)
            .ok_or(Status::Money)?;
        builder
            .add_output(
                Some(ovk.clone()),
                receiver,
                candidate::value::NoteValue::from_raw(amount),
                memo,
            )
            .map_err(|_| Status::Format)?;
    }
    if required != total {
        return Err(Status::BalanceMismatch);
    }
    let (plan, _) = builder
        .build::<i64>(&mut *rng)
        .map_err(|_| Status::Format)?
        .ok_or(Status::Format)?;
    let effect = plan
        .commitment(candidate::bundle::TxVersion::V5)
        .map_err(|_| Status::Format)?
        .into();
    let digest = signing_digest(chain, fee, super::Intent::Spend(payout.as_ref()), effect);
    let new = authorize(
        plan,
        digest,
        &[candidate::keys::SpendAuthorizingKey::from(key)],
        rng,
    )?;
    Transaction::spend(new, fee, payout)
}

/// Translate a historical note into the exit circuit, preserving its commitment, root, and position.
fn exit_witness(
    old: &orchard::Note,
    path: &orchard::tree::MerklePath,
) -> Result<(exit_orchard::Note, exit_orchard::tree::MerklePath), Status> {
    use exit_orchard::{
        note::{RandomSeed, Rho},
        tree::{MerkleHashOrchard, MerklePath},
        value::NoteValue,
    };
    if old.version() != orchard::NoteVersion::V2 {
        return Err(Status::Format);
    }
    let address =
        exit_orchard::Address::from_raw_address_bytes(&old.recipient().to_raw_address_bytes())
            .unwrap();
    let rho = Rho::from_bytes(&old.rho().to_bytes()).unwrap();
    let rseed = Option::from(RandomSeed::from_bytes(*old.rseed().as_bytes(), &rho))
        .ok_or(Status::Encoding)?;
    let note: exit_orchard::Note = Option::from(exit_orchard::Note::from_parts(
        address,
        NoteValue::from_raw(old.value().inner()),
        rho,
        rseed,
        exit_orchard::NoteVersion::V2,
    ))
    .ok_or(Status::Encoding)?;
    let witness = MerklePath::from_parts(
        path.position(),
        path.auth_path()
            .map(|n| MerkleHashOrchard::from_bytes(&n.to_bytes()).unwrap()),
    );
    let original = orchard::note::ExtractedNoteCommitment::from(old.commitment());
    let converted = exit_orchard::note::ExtractedNoteCommitment::from(note.commitment());
    if original.to_bytes() != converted.to_bytes()
        || path.root(original).to_bytes() != witness.root(converted).to_bytes()
    {
        return Err(Status::Encoding);
    }
    Ok((note, witness))
}

/// An output that one of the wallet's own keys opened.
pub struct Received {
    pub index: usize,
    pub note: candidate::Note,
    pub memo: [u8; 512],
    pub external: bool,
}

/// Trial-decrypt both scopes using a local viewing key. The wallet alone learns each note value.
pub fn scan(
    tx: &Transaction,
    fvk: &candidate::keys::FullViewingKey,
) -> Vec<(usize, candidate::Note)> {
    let received = receive(tx, fvk).into_iter();
    received.map(|found| (found.index, found.note)).collect()
}

/// The same scan, with the memo and the scope of the receiving address.
pub fn receive(tx: &Transaction, fvk: &candidate::keys::FullViewingKey) -> Vec<Received> {
    use candidate::keys::{PreparedIncomingViewingKey, Scope};
    let keys = [(Scope::External, true), (Scope::Internal, false)]
        .map(|(scope, external)| (PreparedIncomingViewingKey::new(&fvk.to_ivk(scope)), external));
    tx.new_actions()
        .iter()
        .enumerate()
        .filter_map(|(idx, action)| {
            let domain = candidate::note_encryption::OrchardDomain::for_action(action);
            keys.iter().find_map(|(key, external)| {
                zcash_note_encryption::try_note_decryption(&domain, key, action).map(
                    |(note, _, memo)| Received {
                        index: idx,
                        note,
                        memo,
                        external: *external,
                    },
                )
            })
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    use rand::{rngs::StdRng, SeedableRng};

    #[test]
    fn individually_authorized_legs_cannot_create_one_extra_unit() {
        let (_, historic, witness) = crate::tests::funding();
        rejected_extra_una(historic, witness, 100);
    }

    #[test]
    fn genuine_exit_output_proof_cannot_claim_exit_only_role() {
        let (historical_key, historic, witness) = crate::tests::funding();
        let (note, path) = exit_witness(&historic, &witness).unwrap();
        let key = exit_orchard::keys::SpendingKey::from_bytes(*historical_key.to_bytes()).unwrap();
        let fvk = exit_orchard::keys::FullViewingKey::from(&key);
        let anchor = path.root(note.commitment().into());
        let mut builder = exit_orchard::builder::Builder::new(
            exit_orchard::builder::BundleType::DEFAULT,
            exit::BUNDLE_VERSION,
            exit_orchard::bundle::Flags::ENABLED,
            anchor,
        )
        .unwrap();
        builder.add_spend(fvk.clone(), note, path).unwrap();
        builder
            .add_output(
                None,
                fvk.address_at(0u32, exit_orchard::keys::Scope::External),
                exit_orchard::value::NoteValue::from_raw(1),
                [0; 512],
            )
            .unwrap();
        let mut rng = StdRng::from_seed([0x68; 32]);
        let (bundle, _) = builder.build::<i64>(&mut rng).unwrap().unwrap();
        let proving_key =
            exit_orchard::circuit::ProvingKey::build(exit::BUNDLE_VERSION.circuit_version());
        let digest = [0x69; 32];
        let bundle = bundle
            .create_proof(&proving_key, &mut rng)
            .unwrap()
            .apply_signatures(
                &mut rng,
                digest,
                &[exit_orchard::keys::SpendAuthorizingKey::from(&key)],
            )
            .unwrap();
        bundle
            .verify_proof(&exit_orchard::circuit::VerifyingKey::build(
                exit::BUNDLE_VERSION.circuit_version(),
            ))
            .unwrap();
        let encoded = exit::leg::Leg::from_adversarial_bundle_for_test(bundle).encode();
        let laundered = exit::leg::Leg::decode(&encoded).unwrap();
        assert_eq!(laundered.verify(&digest), Err(Status::Proof));
    }

    fn rejected_extra_una(
        historic: orchard::Note,
        witness: orchard::tree::MerklePath,
        fee: u64,
    ) -> Transaction {
        let chain = crate::tests::domain();
        let key = exit_orchard::keys::SpendingKey::from_bytes([7; 32]).unwrap();
        let (note, path) = exit_witness(&historic, &witness).unwrap();
        let mut debit = exit_orchard::builder::Builder::new(
            exit_orchard::builder::BundleType::DEFAULT,
            exit::BUNDLE_VERSION,
            exit_orchard::bundle::Flags::OUTPUTS_DISABLED,
            path.root(note.commitment().into()),
        )
        .unwrap();
        debit
            .add_spend(exit_orchard::keys::FullViewingKey::from(&key), note, path)
            .unwrap();
        let mut credit = credit_builder().unwrap();
        let dest = receive_address(&spending_key(&[0x42; 32], 0).unwrap(), 0);
        let excess = historic.value().inner() - fee + 1;
        credit
            .add_output(
                None,
                dest,
                candidate::value::NoteValue::from_raw(excess),
                [0; 512],
            )
            .unwrap();
        let mut rng = StdRng::from_seed([0x49; 32]);
        let signed = sign_migration(chain, fee, debit, credit, &key, &mut rng).unwrap();
        let tx = Transaction::decode(&signed.encode().unwrap()).unwrap();
        let crate::Body::Migration { exit, credit, .. } = &tx.body else {
            panic!()
        };
        let digest = signing_digest(
            chain,
            fee,
            crate::Intent::Migration(exit::leg::effect(exit.anchor, &exit.actions)),
            native::leg::effect(credit.anchor, &credit.actions),
        );
        exit.verify(&digest).unwrap();
        credit.verify(&digest).unwrap();
        assert_eq!(
            tx.verify_authorizations(chain),
            Err(Status::BindingSignature)
        );
        let viewer = candidate::keys::FullViewingKey::from(&spending_key(&[0x42; 32], 0).unwrap());
        let received = scan(&tx, &viewer);
        assert_eq!(received.len(), 1);
        assert_eq!(received[0].1.value().inner(), excess);
        tx
    }

    fn fixture_directory() -> std::path::PathBuf {
        std::env::var_os("DINERO_AUDIT_REGTEST_FIXTURES")
            .unwrap()
            .into()
    }

    fn fixture_note(
        dir: &std::path::Path,
    ) -> (
        orchard::keys::SpendingKey,
        orchard::Note,
        orchard::tree::MerklePath,
    ) {
        use incrementalmerkletree::Hashable;
        use orchard::{
            keys::{FullViewingKey, Scope, SpendingKey},
            tree::{MerkleHashOrchard, MerklePath},
        };
        let source =
            crate::legacy::codec::decode(&std::fs::read(dir.join("funding.bundle")).unwrap())
                .unwrap();
        let sk = SpendingKey::from_bytes([7; 32]).unwrap();
        let fvk = FullViewingKey::from(&sk);
        assert_eq!(source.actions().len(), 2);
        let outputs = source.decrypt_outputs_with_keys(&[fvk.to_ivk(Scope::External)]);
        assert_eq!(outputs.len(), 1);
        let (index, _, note, _, _) = outputs[0];
        assert_eq!(note.value().inner(), 50_000);
        let path = MerklePath::from_parts(
            index as u32,
            std::array::from_fn(|level| {
                if level == 0 {
                    MerkleHashOrchard::from_cmx(source.actions()[1 - index].cmx())
                } else {
                    MerkleHashOrchard::empty_root((level as u8).into())
                }
            }),
        );
        (sk, note, path)
    }

    #[test]
    #[ignore = "uses the isolated regtest daemon's first historical funding transaction"]
    fn paired_migrations_from_live_regtest_funding() {
        let dir = fixture_directory();
        let (sk, note, path) = fixture_note(&dir);
        let destination = spending_key(&[0x42; 32], 0).unwrap();
        let accepted = migrate(
            crate::tests::domain(),
            &sk,
            &[(note, path.clone())],
            receive_address(&destination, 0),
            18_252,
            &mut StdRng::from_seed([0x78; 32]),
        )
        .unwrap();
        accepted
            .verify_authorizations(crate::tests::domain())
            .unwrap();
        let alternate = migrate(
            crate::tests::domain(),
            &sk,
            &[(note, path.clone())],
            receive_address(&destination, 0),
            18_252,
            &mut StdRng::from_seed([0x79; 32]),
        )
        .unwrap();
        alternate
            .verify_authorizations(crate::tests::domain())
            .unwrap();
        assert_ne!(accepted.encode().unwrap(), alternate.encode().unwrap());
        let (crate::Body::Migration { exit: first, .. },
             crate::Body::Migration { exit: second, .. }) = (&accepted.body, &alternate.body)
        else { panic!("expected two migrations") };
        assert_eq!(first.actions[0].nullifier(), second.actions[0].nullifier());
        let rejected = rejected_extra_una(note, path, 18_252);
        for (tx, name) in [
            (accepted, "balanced.bin"),
            (alternate, "alternate.bin"),
            (rejected, "extra-una.bin"),
        ] {
            std::fs::write(dir.join(name), tx.encode().unwrap()).unwrap();
        }
        verify_fixture_pair(&dir);
    }

    #[test]
    #[ignore = "reads the public regtest fixtures supplied with the audit"]
    fn verify_archived_migration_pair() {
        verify_fixture_pair(&fixture_directory());
    }

    fn verify_fixture_pair(dir: &std::path::Path) {
        let (sk, note, path) = fixture_note(dir);
        let root = path.root(note.commitment().into()).to_bytes();
        let nf = note
            .nullifier(&orchard::keys::FullViewingKey::from(&sk))
            .to_bytes();
        let viewer = candidate::keys::FullViewingKey::from(&spending_key(&[0x42; 32], 0).unwrap());
        for (name, amount, status) in [
            ("balanced.bin", 31_748, Ok(())),
            ("extra-una.bin", 31_749, Err(Status::BindingSignature)),
        ] {
            let bytes = std::fs::read(dir.join(name)).unwrap();
            assert_eq!(bytes.len(), 18_252);
            let tx = Transaction::decode(&bytes).unwrap();
            let crate::Body::Migration { exit, credit, .. } = &tx.body else {
                panic!()
            };
            assert_eq!(tx.fee(), 18_252);
            assert_eq!(exit.anchor.to_bytes(), root);
            assert_eq!(
                exit.actions
                    .iter()
                    .filter(|a| a.nullifier().to_bytes() == nf)
                    .count(),
                1
            );
            let received = scan(&tx, &viewer);
            assert_eq!(received.len(), 1);
            assert_eq!(received[0].1.value().inner(), amount);
            let digest = tx.digest(crate::tests::domain()).unwrap();
            exit.verify(&digest).unwrap();
            credit.verify(&digest).unwrap();
            let chain = crate::tests::domain();
            let expected_ffi_status = status.as_ref().err().map_or(0, |s| *s as i32);
            assert_eq!(tx.verify_authorizations(chain), status);
            let mut ffi_digest = [0u8; 32];
            // Core calls this byte-oriented entry point with verify=1.
            let ffi_status = unsafe {
                crate::consensus::dinero_shielded_v2_authorize(
                    bytes.as_ptr(),
                    bytes.len(),
                    chain.network as u8,
                    &chain.genesis,
                    chain.upgrade,
                    1,
                    &mut ffi_digest,
                )
            };
            assert_eq!(ffi_status, expected_ffi_status);
            if ffi_status == 0 {
                assert_eq!(ffi_digest, digest);
            }
        }
    }
}
