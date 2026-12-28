//! Rebuild the public parameters from the domain register and check the fixed-base witnesses.
use group::{
    ff::{Field, PrimeField},
    Curve, Group, GroupEncoding,
};
use pasta_curves::{
    arithmetic::{CurveAffine, CurveExt},
    pallas,
};
use std::{collections::BTreeMap, env, fs};

const WIDTH: usize = 8; // Three-bit signed-window gadget in halo2_gadgets.
const FULL: usize = 85;
const SHORT: usize = 22;

fn domain(original: &str) -> &'static str {
    include_str!("../../domains.txt")
        .lines()
        .filter_map(|line| {
            let mut fields = line.split_whitespace();
            fields.next()?;
            (fields.next()? == original).then(|| fields.next().unwrap())
        })
        .next()
        .expect("domain missing from register")
}

fn hash(label: &str, message: &[u8]) -> pallas::Point {
    pallas::Point::hash_to_curve(label)(message)
}

fn emit_point(kind: &str, name: &str, point: pallas::Point) {
    let coords = point.to_affine().coordinates().unwrap();
    println!(
        "{kind} {name} {} {} {}",
        hex::encode(coords.x().to_repr()),
        hex::encode(coords.y().to_repr()),
        hex::encode(point.to_bytes())
    );
}

// The first n-1 windows add offsets of 2 * 8^w. The last cancels their sum.
fn window_ys(base: pallas::Point, count: usize) -> Vec<[pallas::Base; WIDTH]> {
    let mut step = base;
    let mut offset = pallas::Point::identity();
    (0..count)
        .map(|w| {
            let mut point = if w + 1 == count { -offset } else { step + step };
            offset += step + step;
            let row = std::array::from_fn(|_| {
                let y = *point.to_affine().coordinates().unwrap().y();
                point += step;
                y
            });
            step = step.double().double().double();
            row
        })
        .collect()
}

fn roots(ys: &[pallas::Base; WIDTH], z: u64) -> Option<Vec<String>> {
    let z = pallas::Base::from(z);
    ys.iter()
        .map(|y| {
            if bool::from((z - y).sqrt().is_some()) {
                return None;
            }
            let root = Option::<pallas::Base>::from((z + y).sqrt())?;
            // Pick the even canonical root so the byte encoding is reproducible.
            let even = if bool::from(root.is_odd()) {
                -root
            } else {
                root
            };
            Some(hex::encode(even.to_repr()))
        })
        .collect()
}

fn main() {
    let arg = env::args()
        .nth(1)
        .expect("expected window-hints file or --search");
    assert!(
        !arg.starts_with("--") || arg == "--search",
        "unknown generator mode"
    );
    let mut hints = BTreeMap::new();
    if !arg.starts_with("--") {
        for line in fs::read_to_string(&arg).unwrap().lines() {
            let mut parts = line.split_whitespace();
            let name = parts.next().unwrap().to_owned();
            let zs = parts.map(|s| s.parse::<u64>().unwrap()).collect::<Vec<_>>();
            assert!(hints.insert(name, zs).is_none());
        }
    }
    let spend = domain("z.cash:Orchard");
    let value = domain("z.cash:Orchard-cv");
    let note = domain("z.cash:Orchard-NoteCommit");
    let ivk = domain("z.cash:Orchard-CommitIvk");
    let bases = [
        ("spend_auth_g", hash(spend, b"G"), FULL),
        ("spend_auth_g_short", hash(spend, b"G"), SHORT),
        ("nullifier_k", hash(spend, b"K"), FULL),
        ("value_commit_r", hash(value, b"r"), FULL),
        ("value_commit_v", hash(value, b"v"), SHORT),
        ("note_commit_r", hash(&format!("{note}-r"), b""), FULL),
        ("commit_ivk_r", hash(&format!("{ivk}-r"), b""), FULL),
    ];
    for (name, base, count) in bases {
        if !arg.starts_with("--") {
            emit_point("base", name, base);
            assert_eq!(hints[name].len(), count);
        }
        let mut zs = Vec::new();
        for (w, ys) in window_ys(base, count).iter().enumerate() {
            match arg.as_str() {
                "--search" => {
                    let z = (0..).find(|&z| roots(ys, z).is_some()).unwrap();
                    zs.push(z.to_string());
                }
                _ => {
                    let z = hints[name][w];
                    println!(
                        "window {name} {z} {}",
                        roots(ys, z).expect("invalid fixed-base hint").join(" ")
                    );
                }
            }
        }
        if arg == "--search" {
            println!("{name} {}", zs.join(" "));
        }
    }
    if arg.starts_with("--") {
        return;
    }
    assert_eq!(hints.len(), bases.len());
    let q = domain("z.cash:SinsemillaQ");
    emit_point(
        "q",
        "Q_NOTE_COMMITMENT_M_GENERATOR",
        hash(q, format!("{note}-M").as_bytes()),
    );
    emit_point(
        "q",
        "Q_COMMIT_IVK_M_GENERATOR",
        hash(q, format!("{ivk}-M").as_bytes()),
    );
    emit_point(
        "q",
        "Q_MERKLE_CRH",
        hash(q, domain("z.cash:Orchard-MerkleCRH").as_bytes()),
    );
    for i in 0..1024u32 {
        emit_point(
            "s",
            &i.to_string(),
            hash(domain("z.cash:SinsemillaS"), &i.to_le_bytes()),
        );
    }
}
