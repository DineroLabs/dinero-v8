#!/usr/bin/env python3
"""Independently decode all public fields of the private migration reference vector."""
from hashlib import sha256
from pathlib import Path
from struct import pack, unpack_from

VECTORS = Path(__file__).resolve().parent / "vectors"
HEADER = bytes.fromhex("070000000000") + b"DNORCHTX" + bytes([3])
GENESIS = bytes.fromhex("6fb72815ae47a082ff3b0f45246c928888c0d00ef43f232c7ef2ab361c000000")
ACTION_EFFECT_BYTES = 5 * 32 + 580 + 80
ACTION_BYTES = ACTION_EFFECT_BYTES + 64


def leg(raw, tag):
    assert raw[:8] == tag
    count = unpack_from("<I", raw, 8)[0]
    assert 1 <= count <= 8
    anchor = raw[12:44]
    end = 44 + ACTION_BYTES * count
    # All bytes after the actions belong to the single Halo 2 proof.
    assert len(raw[end:]) == 2720 + 2272 * count
    effect = sha256(b"DIN/shielded/migration-leg/v1\0" + tag + anchor + pack("<I", count))
    for start in range(44, end, ACTION_BYTES):
        effect.update(raw[start:start + ACTION_EFFECT_BYTES])
    return effect.digest()


def main():
    tx = (VECTORS / "migration.bin").read_bytes()
    assert tx[:15] == HEADER and 19 <= len(tx) <= 100_000
    assert unpack_from("<I", tx, 15)[0] == len(tx) - 19
    mode, fee = unpack_from("<BQ", tx, 19)
    assert (mode, fee) == (1, 100)
    offset = 28
    effects = []
    for tag in (b"DNMEXIT1", b"DNMCRED1"):
        length = unpack_from("<I", tx, offset)[0]
        assert length <= 65536
        offset += 4
        effects.append(leg(tx[offset:offset + length], tag))
        offset += length
    assert len(tx[offset:]) == 64  # A single, joint binding signature.
    digest = sha256(b"DIN/shielded/private/v1/authorization\0" + bytes([2]) + GENESIS
                    + b"DN02" + HEADER + pack("<BQ", mode, fee) + b"".join(effects))
    assert digest.hexdigest() == "8f2a28607896044706c07198d2121040b4267361076db309bfde05b258e11702"
    assert sha256(sha256(tx).digest()).hexdigest() == "785b29a59f8346589ea60f6634359ba0c3241ef596c9eee65d0140a3cc224c57"
    print(f"Accounted for all {len(tx)} migration bytes and reproduced the authorization digest and txid.")


if __name__ == "__main__":
    main()
