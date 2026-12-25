//! Bounded consensus bridge for Core. All indices are derived from the parsed wire.
use crate::{
    candidate,
    ffi::network,
    wire::{boundary, Reader},
    Body, ChainDomain, Status, Transaction, MAX_TRANSACTION_BYTES,
};
use candidate::tree::MerkleHashOrchard as Node;
use incrementalmerkletree::{frontier::Frontier, Position};
use sha2::{Digest, Sha256};

fn index(domain: &[u8], value: [u8; 32]) -> [u8; 32] {
    let mut hash = Sha256::new();
    hash.update(domain);
    hash.update(value);
    hash.finalize().into()
}
pub(super) fn anchor(value: [u8; 32]) -> [u8; 32] {
    index(b"DIN/shielded/native-anchor/v1\0", value)
}
pub(super) fn nullifier(value: [u8; 32]) -> [u8; 32] {
    index(b"DIN/shielded/native-nullifier/v1\0", value)
}
#[repr(C)]
#[derive(Default)]
pub struct Effects {
    pub(super) fee: u64,
    pub(super) native_count: u32,
    pub(super) exit_count: u32,
    pub(super) anchor: [u8; 32],
    pub(super) exit_nullifiers: [[u8; 32]; 8],
    pub(super) native_nullifiers: [[u8; 32]; 8],
    pub(super) commitments: [[u8; 32]; 8],
}
pub(super) unsafe fn frame<'a>(p: *const u8, n: usize) -> Result<&'a [u8], Status> {
    if p.is_null() {
        return Err(Status::NullArgument);
    }
    if n > MAX_TRANSACTION_BYTES {
        return Err(Status::Limit);
    }
    Ok(unsafe { std::slice::from_raw_parts(p, n) })
}
#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_effect(
    p: *const u8,
    n: usize,
    out: *mut Effects,
) -> i32 {
    unsafe { dinero_shielded_v2_effect_with_payout(p, n, out, std::ptr::null_mut()) }
}

#[repr(C)]
pub struct PublicPayout {
    pub(super) amount: u64,
    pub(super) len: u32,
    pub(super) script: [u8; 34],
}

#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_effect_with_payout(
    p: *const u8,
    n: usize,
    out: *mut Effects,
    payout: *mut PublicPayout,
) -> i32 {
    boundary(|| {
        if out.is_null() {
            return Err(Status::NullArgument);
        }
        crate::fingerprint::check()?;
        let tx = Transaction::decode(unsafe { frame(p, n)? })?;
        let mut public = PublicPayout {
            amount: 0,
            len: 0,
            script: [0; 34],
        };
        if let Some(output) = tx.payout() {
            // Consumers of the original ABI cannot account for a transparent payout.
            if payout.is_null() {
                return Err(Status::Format);
            }
            public.amount = output.amount;
            public.len = output.script.len() as u32;
            public.script[..output.script.len()].copy_from_slice(&output.script);
        }
        let mut effects = Effects {
            fee: tx.fee(),
            native_count: tx.new_actions().len() as u32,
            ..Default::default()
        };
        match &tx.body {
            Body::Migration { exit, .. } => {
                effects.anchor = exit.anchor.to_bytes();
                effects.exit_count = exit.actions.len() as u32;
                for (i, a) in exit.actions.iter().enumerate() {
                    effects.exit_nullifiers[i] = a.nullifier().to_bytes();
                }
            }
            Body::Spend(b, _) => effects.anchor = anchor(b.anchor().to_bytes()),
            // Consumers of this ABI cannot account for public inputs.
            Body::Funding(_) => return Err(Status::Format),
        }
        for (i, a) in tx.new_actions().iter().enumerate() {
            effects.native_nullifiers[i] = nullifier(a.nullifier().to_bytes());
            effects.commitments[i] = a.cmx().to_bytes();
        }
        if !payout.is_null() {
            unsafe { payout.write(public) };
        }
        unsafe { out.write(effects) };
        Ok(())
    })
}
#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_authorize(
    p: *const u8,
    n: usize,
    id: u8,
    genesis: *const [u8; 32],
    upgrade: u32,
    verify: u8,
    out: *mut [u8; 32],
) -> i32 {
    boundary(|| {
        if genesis.is_null() || out.is_null() {
            return Err(Status::NullArgument);
        }
        crate::fingerprint::check()?;
        if verify > 1 {
            return Err(Status::Format);
        }
        let tx = Transaction::decode(unsafe { frame(p, n)? })?;
        let domain = ChainDomain {
            network: network(id)?,
            genesis: unsafe { *genesis },
            upgrade,
        };
        if verify == 1 {
            tx.verify_authorizations(domain)?;
        }
        unsafe { out.write(tx.digest(domain)?) };
        Ok(())
    })
}
type Tree = Frontier<Node, 32>;
#[repr(C)]
pub struct NativeFrontier {
    root: [u8; 32],
    index_root: [u8; 32],
    count: u64,
    len: u32,
    bytes: [u8; 1073],
}
const MAGIC: &[u8; 8] = b"DNORFR02";
fn node(bytes: [u8; 32]) -> Result<Node, Status> {
    Option::from(Node::from_bytes(&bytes)).ok_or(Status::Encoding)
}
fn read(bytes: &[u8]) -> Result<Tree, Status> {
    if bytes.is_empty() {
        return Ok(Tree::empty());
    }
    let mut r = Reader::new(bytes);
    if r.take(8)? != MAGIC {
        return Err(Status::Format);
    }
    let size = u64::from_le_bytes(r.array()?);
    if size > 1 << 32 {
        return Err(Status::Limit);
    }
    let tree = if size == 0 {
        Tree::empty()
    } else {
        let leaf = node(r.array()?)?;
        let count = r.byte()? as u32;
        if count != (size - 1).count_ones() {
            return Err(Status::Format);
        }
        let mut ommers = Vec::with_capacity(count as usize);
        for _ in 0..count {
            ommers.push(node(r.array()?)?);
        }
        Tree::from_parts(Position::from(size - 1), leaf, ommers).map_err(|_| Status::Format)?
    };
    r.finish()?;
    Ok(tree)
}
#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_append(
    p: *const u8,
    n: usize,
    leaves: *const [u8; 32],
    count: usize,
    out: *mut NativeFrontier,
) -> i32 {
    boundary(|| {
        if out.is_null() || (n != 0 && p.is_null()) || (count != 0 && leaves.is_null()) {
            return Err(Status::NullArgument);
        }
        if n > 1073 || count > 8 {
            return Err(Status::Limit);
        }
        let input = if n == 0 {
            &[]
        } else {
            unsafe { std::slice::from_raw_parts(p, n) }
        };
        let mut tree = read(input)?;
        for i in 0..count {
            if !tree.append(node(unsafe { *leaves.add(i) })?) {
                return Err(Status::Limit);
            }
        }
        let mut bytes = Vec::from(*MAGIC);
        bytes.extend(tree.tree_size().to_le_bytes());
        if let Some(f) = tree.value() {
            bytes.extend(f.leaf().to_bytes());
            bytes.push(f.ommers().len() as u8);
            for ommer in f.ommers() {
                bytes.extend(ommer.to_bytes());
            }
        }
        let root = tree.root().to_bytes();
        let mut result = NativeFrontier {
            root,
            index_root: anchor(root),
            count: tree.tree_size(),
            len: bytes.len() as u32,
            bytes: [0; 1073],
        };
        result.bytes[..bytes.len()].copy_from_slice(&bytes);
        unsafe { out.write(result) };
        Ok(())
    })
}

#[repr(C)]
pub struct OwnedNote {
    amount: u64,
    index: u32,
    external: u32,
    nullifier: [u8; 32],
    recipient: [u8; 43],
    memo: [u8; 512],
}
#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_notes(
    p: *const u8,
    n: usize,
    key: *const [u8; 96],
    out: *mut [OwnedNote; 8],
    count: *mut u32,
) -> i32 {
    boundary(|| {
        if key.is_null() || out.is_null() || count.is_null() {
            return Err(Status::NullArgument);
        }
        let full = candidate::keys::FullViewingKey::from_bytes(unsafe { &*key })
            .ok_or(Status::Encoding)?;
        let tx = Transaction::decode(unsafe { frame(p, n)? })?;
        let mut rows = std::array::from_fn(|_| OwnedNote {
            amount: 0,
            index: 0,
            external: 0,
            nullifier: [0; 32],
            recipient: [0; 43],
            memo: [0; 512],
        });
        let mut used = 0;
        for found in crate::wallet::receive(&tx, &full) {
            let note = found.note;
            let amount = note.value().inner();
            if amount == 0 {
                continue;
            }
            rows[used] = OwnedNote {
                amount,
                index: found.index as u32,
                external: found.external as u32,
                nullifier: nullifier(note.nullifier(&full).to_bytes()),
                recipient: note.recipient().to_raw_address_bytes(),
                memo: found.memo,
            };
            used += 1;
        }
        unsafe {
            out.write(rows);
            count.write(used as u32)
        };
        Ok(())
    })
}
#[no_mangle]
pub unsafe extern "C" fn dinero_shielded_v2_path(
    leaves: *const [u8; 32],
    count: usize,
    position: u32,
    root: *mut [u8; 32],
    out: *mut [[u8; 32]; 32],
) -> i32 {
    use incrementalmerkletree::{frontier::CommitmentTree, witness::IncrementalWitness};
    boundary(|| {
        if leaves.is_null() || root.is_null() || out.is_null() {
            return Err(Status::NullArgument);
        }
        if count as u64 > (1u64 << 32)
            || position as usize >= count
            || count > isize::MAX as usize / 32
        {
            return Err(Status::Limit);
        }
        let leaves = unsafe { std::slice::from_raw_parts(leaves, count) };
        let (before, after) = leaves.split_at(position as usize + 1);
        let mut tree = CommitmentTree::<Node, 32>::empty();
        for leaf in before {
            tree.append(node(*leaf)?).map_err(|_| Status::Limit)?;
        }
        let mut witness = IncrementalWitness::from_tree(tree).ok_or(Status::Format)?;
        for leaf in after {
            witness.append(node(*leaf)?).map_err(|_| Status::Limit)?;
        }
        let path = witness.path().ok_or(Status::Format)?;
        let nodes = std::array::from_fn(|i| path.path_elems()[i].to_bytes());
        unsafe {
            root.write(witness.root().to_bytes());
            out.write(nodes);
        }
        Ok(())
    })
}
