//! C entry points for the shared wallet rehearsal. Buffer contracts are in the public header.
use super::{
    candidate, wallet, wire::boundary, ChainDomain, Network, Status, Transaction,
    MAX_TRANSACTION_BYTES,
};
use candidate::keys::{FullViewingKey, Scope};

pub(super) fn network(id: u8) -> Result<Network, Status> {
    match id {
        0 => Ok(Network::Main),
        1 => Ok(Network::Test),
        2 => Ok(Network::Regtest),
        _ => Err(Status::Format),
    }
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_check_receiver(
    p: *const u8,
    len: usize,
    id: u8,
) -> i32 {
    boundary(|| {
        if p.is_null() || !(1..=90).contains(&len) {
            return Err(Status::Encoding);
        }
        let bytes = unsafe { std::slice::from_raw_parts(p, len) };
        let text = std::str::from_utf8(bytes).map_err(|_| Status::Encoding)?;
        wallet::decode_address(text, network(id)?)?;
        Ok(())
    })
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_viewing_key(
    seed: *const u8,
    seed_len: usize,
    account: u32,
    out: *mut [u8; 96],
) -> i32 {
    boundary(|| {
        if seed.is_null() || out.is_null() {
            return Err(Status::NullArgument);
        }
        if !(32..=252).contains(&seed_len) {
            return Err(Status::Limit);
        }
        let key = wallet::spending_key(
            unsafe { std::slice::from_raw_parts(seed, seed_len) },
            account,
        )?;
        let full = FullViewingKey::from(&key);
        unsafe { out.write(full.to_bytes()) };
        Ok(())
    })
}

/// NUL-terminated text of a viewing key.
#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_viewing_key_text(
    key: *const [u8; 96],
    id: u8,
    out: *mut [u8; 192],
) -> i32 {
    boundary(|| {
        if key.is_null() || out.is_null() {
            return Err(Status::NullArgument);
        }
        let full = FullViewingKey::from_bytes(unsafe { &*key }).ok_or(Status::Encoding)?;
        let text = wallet::encode_viewing_key(&full, network(id)?);
        let mut encoded = [0u8; 192];
        encoded[..text.len()].copy_from_slice(text.as_bytes());
        unsafe { out.write(encoded) };
        Ok(())
    })
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_receive_address(
    key: *const [u8; 96],
    id: u8,
    index: u32,
    out: *mut [u8; 91],
) -> i32 {
    unsafe { own_address(key, id, index, Scope::External, out) }
}

/// Where the wallet sends its own change and the notes it moves out of the old pool.
#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_change_address(
    key: *const [u8; 96],
    id: u8,
    out: *mut [u8; 91],
) -> i32 {
    unsafe { own_address(key, id, 0, Scope::Internal, out) }
}

unsafe fn own_address(
    key: *const [u8; 96],
    id: u8,
    index: u32,
    scope: Scope,
    out: *mut [u8; 91],
) -> i32 {
    boundary(|| {
        if key.is_null() || out.is_null() {
            return Err(Status::NullArgument);
        }
        let full = FullViewingKey::from_bytes(unsafe { &*key }).ok_or(Status::Encoding)?;
        let text = wallet::encode_address(full.address_at(index, scope), network(id)?);
        let mut encoded = [0u8; 91];
        encoded[..text.len()].copy_from_slice(text.as_bytes());
        unsafe { out.write(encoded) };
        Ok(())
    })
}

#[repr(C)]
pub struct Receipt {
    txid: [u8; 32],
    fee: u64,
    received: u64,
    received_notes: u32,
    reserved: u32,
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_inspect(
    tx: *const u8,
    len: usize,
    id: u8,
    genesis: *const [u8; 32],
    upgrade: u32,
    viewing_key: *const [u8; 96],
    out: *mut Receipt,
) -> i32 {
    boundary(|| {
        if tx.is_null() || genesis.is_null() || out.is_null() {
            return Err(Status::NullArgument);
        }
        if len > MAX_TRANSACTION_BYTES {
            return Err(Status::Limit);
        }
        let chain = ChainDomain {
            network: network(id)?,
            genesis: unsafe { *genesis },
            upgrade,
        };
        let full = unsafe { viewing_key.as_ref() }
            .map(|key| FullViewingKey::from_bytes(key).ok_or(Status::Encoding))
            .transpose()?;
        let decoded = Transaction::decode(unsafe { std::slice::from_raw_parts(tx, len) })?;
        decoded.verify_authorizations(chain)?;
        let mut receipt = Receipt {
            txid: decoded.txid()?,
            fee: decoded.fee(),
            received: 0,
            received_notes: 0,
            reserved: 0,
        };
        if let Some(key) = full {
            for (_, note) in wallet::scan(&decoded, &key) {
                receipt.received = receipt
                    .received
                    .checked_add(note.value().inner())
                    .ok_or(Status::Money)?;
                receipt.received_notes += 1;
            }
        }
        unsafe { out.write(receipt) };
        Ok(())
    })
}

#[repr(C)]
pub struct Witness {
    source: *const u8,
    source_len: usize,
    index: u32,
    position: u32,
    siblings: [[u8; 32]; 32],
}

impl Witness {
    unsafe fn source(&self) -> Result<&[u8], Status> {
        if self.source.is_null() {
            return Err(Status::NullArgument);
        }
        if self.source_len > MAX_TRANSACTION_BYTES {
            return Err(Status::Limit);
        }
        Ok(unsafe { std::slice::from_raw_parts(self.source, self.source_len) })
    }

    fn nodes<T>(&self, parse: impl Fn(&[u8; 32]) -> Option<T>) -> Result<[T; 32], Status> {
        self.siblings
            .iter()
            .map(|row| parse(row).ok_or(Status::Encoding))
            .collect::<Result<Vec<_>, _>>()?
            .try_into()
            .map_err(|_| Status::Format)
    }
}

#[repr(C)]
pub struct Payment {
    amount: u64,
    address: [u8; 91],
    memo: [u8; 512],
}

#[repr(C)]
pub struct BuildRequest {
    seed: *const u8,
    seed_len: usize,
    account: u32,
    network: u8,
    kind: u8,
    genesis: [u8; 32],
    upgrade: u32,
    fee: u64,
    anchor: [u8; 32],
    inputs: *const Witness,
    input_count: usize,
    outputs: *const Payment,
    output_count: usize,
}

#[repr(C)]
pub struct BuiltTransaction {
    len: u32,
    bytes: [u8; MAX_TRANSACTION_BYTES],
}

pub(super) fn prove_on_wallet_pool<T: Send>(
    build: impl FnOnce(&mut rand::rngs::StdRng) -> Result<T, Status> + Send,
) -> Result<T, Status> {
    use rand::SeedableRng;
    use std::sync::{Mutex, OnceLock};
    static LOCK: Mutex<()> = Mutex::new(());
    static WORKERS: OnceLock<Result<rayon::ThreadPool, rayon::ThreadPoolBuildError>> =
        OnceLock::new();
    let _guard = LOCK.lock().map_err(|_| Status::Panic)?;
    let pool = WORKERS
        .get_or_init(|| rayon::ThreadPoolBuilder::new().num_threads(2).build())
        .as_ref()
        .map_err(|_| Status::Limit)?;
    let mut rng =
        rand::rngs::StdRng::try_from_rng(&mut rand::rngs::SysRng).map_err(|_| Status::Panic)?;
    pool.install(|| build(&mut rng))
}

// The host supplies validated funding data and the selected parent anchor. Trial
// decryption and recomputing each root bind the wallet's note to those inputs.
unsafe fn build_for_wallet(
    request: &BuildRequest,
    payout: Option<super::Payout>,
) -> Result<Transaction, Status> {
    use crate::wire::{MAX_ACTIONS, MAX_MONEY};
    if request.seed.is_null()
        || request.inputs.is_null()
        || (request.output_count != 0 && request.outputs.is_null())
    {
        return Err(Status::NullArgument);
    }
    if !(32..=252).contains(&request.seed_len)
        || !(1..=MAX_ACTIONS).contains(&request.input_count)
        || request.output_count > MAX_ACTIONS
        || (request.output_count == 0 && payout.is_none())
        || request.fee > MAX_MONEY
    {
        return Err(Status::Limit);
    }
    let chain = ChainDomain {
        network: network(request.network)?,
        genesis: request.genesis,
        upgrade: request.upgrade,
    };
    if (request.kind == super::Kind::Withdrawal as u8) != payout.is_some() {
        return Err(Status::Format);
    }
    let fee = request.fee;
    let seed = unsafe { std::slice::from_raw_parts(request.seed, request.seed_len) };
    let sources = unsafe { std::slice::from_raw_parts(request.inputs, request.input_count) };
    let outputs = if request.output_count == 0 {
        &[]
    } else {
        unsafe { std::slice::from_raw_parts(request.outputs, request.output_count) }
    }
    .iter()
    .map(|payment| {
        let address =
            std::ffi::CStr::from_bytes_until_nul(&payment.address).map_err(|_| Status::Encoding)?;
        Ok((
            wallet::decode_address(
                address.to_str().map_err(|_| Status::Encoding)?,
                chain.network,
            )?,
            payment.amount,
            payment.memo,
        ))
    })
    .collect::<Result<Vec<_>, Status>>()?;
    if request.kind == super::Kind::Migration as u8 {
        if outputs.len() != 1 {
            return Err(Status::Format);
        }
        let account = zip32::AccountId::try_from(request.account).map_err(|_| Status::Limit)?;
        let key = orchard::keys::SpendingKey::from_zip32_seed(seed, wallet::COIN_TYPE, account)
            .map_err(|_| Status::Encoding)?;
        let fvk = orchard::keys::FullViewingKey::from(&key);
        let scopes = [
            orchard::keys::Scope::External,
            orchard::keys::Scope::Internal,
        ];
        let keys = scopes.map(|scope| fvk.to_ivk(scope));
        let mut notes = Vec::with_capacity(sources.len());
        let mut total = 0u64;
        for source in sources {
            let bundle = crate::legacy::codec::decode(unsafe { source.source()? })?;
            let (note, _, _) = keys
                .iter()
                .find_map(|k| bundle.decrypt_output_with_key(source.index as usize, k))
                .ok_or(Status::Encoding)?;
            let nodes = source.nodes(|b| orchard::tree::MerkleHashOrchard::from_bytes(b).into())?;
            let path = orchard::tree::MerklePath::from_parts(source.position, nodes);
            if path.root(note.commitment().into()).to_bytes() != request.anchor {
                return Err(Status::Format);
            }
            total = total
                .checked_add(note.value().inner())
                .filter(|sum| *sum <= MAX_MONEY)
                .ok_or(Status::Money)?;
            notes.push((note, path));
        }
        let (dest, amount, memo) = outputs[0];
        if memo != [0; 512] {
            return Err(Status::Format);
        }
        if total.checked_sub(fee) != Some(amount) {
            return Err(Status::BalanceMismatch);
        }
        prove_on_wallet_pool(move |rng| wallet::migrate(chain, &key, &notes, dest, fee, rng))
    } else if request.kind == super::Kind::Payment as u8 || payout.is_some() {
        let key = wallet::spending_key(seed, request.account)?;
        let fvk = FullViewingKey::from(&key);
        let mut notes = Vec::with_capacity(sources.len());
        for source in sources {
            let tx = Transaction::decode(unsafe { source.source()? })?;
            let (_, note) = wallet::scan(&tx, &fvk)
                .into_iter()
                .find(|(i, _)| *i == source.index as usize)
                .ok_or(Status::Encoding)?;
            let nodes =
                source.nodes(|b| candidate::tree::MerkleHashOrchard::from_bytes(b).into())?;
            let path = candidate::tree::MerklePath::from_parts(source.position, nodes);
            if path.root(note.commitment().into()).to_bytes() != request.anchor {
                return Err(Status::Format);
            }
            notes.push((note, path));
        }
        prove_on_wallet_pool(move |rng| {
            wallet::spend(chain, &key, &notes, &outputs, fee, payout, rng)
        })
    } else {
        Err(Status::Format)
    }
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_build(
    request: *const BuildRequest,
    out: *mut BuiltTransaction,
) -> i32 {
    boundary(|| unsafe { build_into(request, None, out) })
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_withdraw(
    request: *const BuildRequest,
    script: *const u8,
    len: usize,
    amount: u64,
    out: *mut BuiltTransaction,
) -> i32 {
    boundary(|| {
        if script.is_null() || len > 34 {
            return Err(Status::Format);
        }
        let payout =
            super::Payout::new(amount, unsafe { std::slice::from_raw_parts(script, len) })?;
        unsafe { build_into(request, Some(payout), out) }
    })
}

unsafe fn build_into(
    request: *const BuildRequest,
    payout: Option<super::Payout>,
    out: *mut BuiltTransaction,
) -> Result<(), Status> {
    if request.is_null() || out.is_null() {
        return Err(Status::NullArgument);
    }
    let tx = unsafe { build_for_wallet(&*request, payout) }?;
    let frame = tx.encode()?;
    unsafe {
        std::ptr::copy_nonoverlapping(
            frame.as_ptr(),
            std::ptr::addr_of_mut!((*out).bytes).cast::<u8>(),
            frame.len(),
        );
        std::ptr::addr_of_mut!((*out).len).write(frame.len() as u32);
    }
    Ok(())
}
