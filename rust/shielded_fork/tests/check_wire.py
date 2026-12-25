#!/usr/bin/env python3
"""Independently decode all public fields of the migration and funding reference vectors."""
from hashlib import blake2b, sha256
from pathlib import Path
from struct import pack, unpack_from

VECTORS = Path(__file__).resolve().parent / "vectors"
HEADER = bytes.fromhex("070000000000") + b"DNORCHTX" + bytes([3])
GENESIS = bytes.fromhex("6fb72815ae47a082ff3b0f45246c928888c0d00ef43f232c7ef2ab361c000000")
# The root of a Dinero tree without notes, as in the migration's credit leg.
EMPTY_ROOT = bytes.fromhex("bd1fcae06a93064c719d84ef4e7e903af0df02400cd439d53118aeab1d270d09")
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


def native_effect(raw):
    """The Orchard v5 transaction digest under Dinero's personalizations."""
    assert raw[:9] == b"DNORCH02" + bytes([2])
    flags, count, balance = unpack_from("<BIq", raw, 9)
    anchor = raw[22:54]
    assert 1 <= count <= 8
    end = 54 + ACTION_BYTES * count
    proof = unpack_from("<I", raw, end)[0]
    assert proof == 2720 + 2272 * count and len(raw) == end + 4 + proof + 64
    compact, memos, rest = (blake2b(digest_size=32, person=person) for person in
                            (b"DNR2-Compact____", b"DNR2-Memos______", b"DNR2-Noncompact_"))
    for start in range(54, end, ACTION_BYTES):
        action = raw[start:start + ACTION_EFFECT_BYTES]
        cv, nullifier, rk, cmx, epk = (action[i:i + 32] for i in range(0, 160, 32))
        sealed, out = action[160:740], action[740:]
        compact.update(nullifier + cmx + epk + sealed[:52])
        memos.update(sealed[52:564])
        rest.update(cv + rk + sealed[564:] + out)
    effect = blake2b(compact.digest() + memos.digest() + rest.digest() + pack("<Bq", flags, balance) + anchor,
                     digest_size=32, person=b"DNR2-Effect_____")
    return flags, balance, anchor, effect.digest()


def check_funding():
    tx = (VECTORS / "funding.bin").read_bytes()
    # The spent outputs come from the chain. They are signed but not in the frame.
    coins = [(5_000, bytes([0, 20]) + b"\x97" * 20), (3_000, bytes([0x51, 32]) + b"\x65" * 32)]
    assert tx[:15] == HEADER and unpack_from("<I", tx, 15)[0] == len(tx) - 19
    kind, fee, count = unpack_from("<BQI", tx, 19)
    assert (kind, fee, count) == (4, 100, len(coins))
    offset, public, stripped = 32, pack("<I", count), tx[:15] + b"SIZE" + tx[19:32]
    for amount, script in coins:
        outpoint = tx[offset:offset + 36]
        script_sig, sequence, items = unpack_from("<III", tx, offset + 36)
        assert script_sig == 0
        stripped += outpoint + pack("<III", 0, sequence, 0)
        public += outpoint + pack("<IQI", sequence, amount, len(script)) + script
        offset += 48
        for _ in range(items):
            offset += 4 + unpack_from("<I", tx, offset)[0]
    changes, change, length = unpack_from("<IQI", tx, offset)
    assert (changes, change) == (1, 900)
    end = offset + 16 + length + 4  # The change script and the lock time.
    size = unpack_from("<I", tx, end)[0]
    flags, balance, anchor, effect = native_effect(tx[end + 4:])
    assert size == len(tx) - end - 4 <= 65536
    assert flags == 2 and anchor == EMPTY_ROOT
    assert -balance == sum(amount for amount, _ in coins) - change - fee == 7_000
    digest = sha256(b"DIN/shielded/private/v1/authorization\0" + bytes([2]) + GENESIS + b"DN02" + HEADER
                    + pack("<BQ", kind, fee) + public + tx[offset:end] + effect)
    assert digest.hexdigest() == "dd336ab9630a426e8faf4dfc9f9266cc57d8de7c33fa4838881e3b12ac73f0c6"
    # Public signatures are not part of the transaction ID.
    stripped = (stripped + tx[offset:]).replace(b"SIZE", pack("<I", len(stripped) + len(tx) - offset - 19), 1)
    assert sha256(sha256(stripped).digest()).hexdigest() == "e4788e1c8b6a6916d4b5b99e6d54d69cd25b0501095a74b691127ca9c26328aa"
    print(f"Accounted for all {len(tx)} funding bytes and reproduced the authorization digest and txid.")


def main():
    check_funding()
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
