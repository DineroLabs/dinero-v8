#ifndef DINERO_SHIELDED_V2_H
#define DINERO_SHIELDED_V2_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Experimental wallet ABI. All buffers must be valid and non-aliasing for the
 * call. Zero means success. On error the output buffer is untouched. Network
 * values are main=0, test=1, regtest=2. Genesis and txid use raw wire order. */
int32_t dinero_shielded_v2_viewing_key(const uint8_t *seed, size_t seed_len,
                                       uint32_t account, uint8_t out[96]);
/* The key as text (dinshview1..., tdinshview1..., rdinshview1...), for an auditor. */
int32_t dinero_shielded_v2_viewing_key_text(const uint8_t viewing_key[96],
                                            uint8_t network, char out[192]);
int32_t dinero_shielded_v2_receive_address(const uint8_t viewing_key[96],
                                           uint8_t network, uint32_t index,
                                           char out[91]);
/* The account's own change address. Never hand it out. */
int32_t dinero_shielded_v2_change_address(const uint8_t viewing_key[96],
                                          uint8_t network, char out[91]);

/* Public consensus effects. Historical exit nullifiers retain their original
 * identifiers. Native nullifiers and anchor lookups use separate index domains. */
typedef struct {
    uint64_t fee;
    uint32_t native_count, exit_count;
    uint8_t anchor[32], exit_nullifiers[8][32], native_nullifiers[8][32], commitments[8][32];
} dinero_shielded_v2_effects;
int32_t dinero_shielded_v2_effect(const uint8_t*, size_t, dinero_shielded_v2_effects*);
/* The original effect API rejects withdrawals. A zero length here means no public output. */
typedef struct { uint64_t amount; uint32_t len; uint8_t script[34]; } dinero_shielded_v2_payout;
int32_t dinero_shielded_v2_effect_with_payout(const uint8_t*, size_t, dinero_shielded_v2_effects*,
                                            dinero_shielded_v2_payout*);
int32_t dinero_shielded_v2_authorize(const uint8_t*, size_t, uint8_t network,
                                    const uint8_t genesis[32], uint32_t upgrade,
                                    uint8_t verify, uint8_t digest[32]);
typedef struct {
    uint8_t root[32], index_root[32];
    uint64_t count;
    uint32_t len;
    uint8_t bytes[1073];
} dinero_shielded_v2_frontier;
/* external: the receiver was one that the account hands out, not its own change address. */
typedef struct {
    uint64_t amount;
    uint32_t index, external;
    uint8_t nullifier[32], recipient[43], memo[512];
} dinero_shielded_v2_note;
/* Wallet-only scan of an already authenticated transaction and its native tree. */
int32_t dinero_shielded_v2_notes(const uint8_t*, size_t, const uint8_t viewing_key[96],
                                dinero_shielded_v2_note out[8], uint32_t* count);
int32_t dinero_shielded_v2_check_receiver(const uint8_t*, size_t, uint8_t network);
int32_t dinero_shielded_v2_path(const uint8_t*, size_t, uint32_t position,
                               uint8_t root[32], uint8_t siblings[32][32]);
/* An empty input initializes a native tree. Nonempty input must be canonical. */
int32_t dinero_shielded_v2_append(const uint8_t*, size_t, const uint8_t*, size_t,
                                 dinero_shielded_v2_frontier*);

typedef struct {
    uint8_t txid[32];
    uint64_t fee;
    uint64_t received;
    uint32_t received_notes;
    uint32_t reserved;
} dinero_shielded_v2_receipt;

/* Checks the canonical frame, joint value commitment, signatures and proofs.
 * An optional viewing key scans external and internal outputs. 'received'
 * counts outputs in this transaction only. The host checks active-chain
 * membership, anchors, nullifiers and available supply before crediting funds. */
int32_t dinero_shielded_v2_inspect(const uint8_t *tx, size_t len, uint8_t network,
                                   const uint8_t genesis[32], uint32_t upgrade,
                                   const uint8_t *viewing_key,
                                   dinero_shielded_v2_receipt *out);

typedef struct {
    const uint8_t *source;
    size_t source_len;
    uint32_t index, position;
    uint8_t siblings[32][32];
} dinero_shielded_v2_witness;

typedef struct { uint64_t amount; char address[91]; uint8_t memo[512]; /* All zero means none. */ } dinero_shielded_v2_payment;
typedef struct {
    const uint8_t *seed;
    size_t seed_len;
    uint32_t account;
    uint8_t network, kind;
    uint8_t genesis[32];
    uint32_t upgrade;
    uint64_t fee;
    uint8_t anchor[32];
    const dinero_shielded_v2_witness *inputs;
    size_t input_count;
    const dinero_shielded_v2_payment *outputs;
    size_t output_count;
} dinero_shielded_v2_build_request;

typedef struct { uint32_t len; uint8_t bytes[100000]; } dinero_shielded_v2_transaction;

/* Kind 1 sweeps the selected legacy notes into one new receiver. For each
 * witness, source is the confirmed historical inner bundle. Kind 2 spends new
 * notes and source is the confirmed full new-format transaction. The host
 * supplies the authenticated tree position, siblings and common parent anchor.
 * Include change in the output list. Inputs and outputs are each bounded at 8.
 * Amounts, seed and paths in this local request are private wallet data. */
int32_t dinero_shielded_v2_build(const dinero_shielded_v2_build_request *request,
                                 dinero_shielded_v2_transaction *out);

/* Kind 3 spends native notes and returns optional shielded change in outputs. */
int32_t dinero_shielded_v2_withdraw(const dinero_shielded_v2_build_request*, const uint8_t *script,
                                    size_t len, uint64_t amount, dinero_shielded_v2_transaction*);

/* Kind 4 spends public coins, creates native notes and has at most one public change
 * output. The calls above that take a frame refuse it, because its digest needs the
 * coins it spends. The host resolves those coins and checks their owners' signatures
 * over the digest, their maturity and their locks. */
typedef struct {
    uint8_t txid[32];
    uint32_t vout, sequence;
    uint64_t amount;
    const uint8_t *script;
    size_t script_len;
} dinero_shielded_v2_coin;
typedef struct {
    uint8_t network;
    uint8_t genesis[32];
    uint32_t upgrade;
    uint64_t fee;
    uint32_t lock_time;
    const dinero_shielded_v2_coin *coins; /* In input order. */
    size_t coin_count;
    dinero_shielded_v2_payout change; /* A zero length means none. */
} dinero_shielded_v2_funding_context;
typedef struct {
    dinero_shielded_v2_effects effects;
    uint8_t effect[32];
    int64_t value_balance; /* Negative: what enters the pool. */
} dinero_shielded_v2_funding_facts;
int32_t dinero_shielded_v2_funding_effect(const uint8_t*, size_t, dinero_shielded_v2_funding_facts*);
/* The digest exists only when coins = change + fee + what enters the pool. */
int32_t dinero_shielded_v2_funding_digest(const dinero_shielded_v2_funding_context*,
                                         const dinero_shielded_v2_funding_facts*, uint8_t digest[32]);
/* Refuses a context that differs from the frame. verify=1 also checks the bundle. */
int32_t dinero_shielded_v2_funding_authorize(const uint8_t*, size_t, const dinero_shielded_v2_funding_context*,
                                            uint8_t verify, uint8_t digest[32]);

int32_t dinero_shielded_v2_receiver_decode(const uint8_t *text, size_t len, uint8_t network, uint8_t out[43]);
int32_t dinero_shielded_v2_receiver_encode(const uint8_t receiver[43], uint8_t network, char out[91]);

/* A plan fixes the notes before the public inputs are signed. Its capsule rebuilds
 * the same plan after a restart. The capsule is private wallet data. */
typedef struct dinero_shielded_v2_plan dinero_shielded_v2_plan;
typedef struct { uint64_t amount; uint8_t receiver[43]; uint8_t memo[512]; } dinero_shielded_v2_funding_payment;
typedef struct { uint32_t len; uint8_t bytes[4676]; } dinero_shielded_v2_capsule;
typedef struct { uint32_t len; uint8_t bytes[65536]; } dinero_shielded_v2_bundle;
int32_t dinero_shielded_v2_funding_plan(const uint8_t viewing_key[96], const dinero_shielded_v2_funding_payment*,
                                       size_t count, dinero_shielded_v2_plan **out);
int32_t dinero_shielded_v2_funding_restore(const uint8_t viewing_key[96], const uint8_t*, size_t,
                                          dinero_shielded_v2_plan **out);
/* The fee is not part of a plan and reads as zero. */
int32_t dinero_shielded_v2_funding_plan_facts(const dinero_shielded_v2_plan*, dinero_shielded_v2_funding_facts*);
int32_t dinero_shielded_v2_funding_capsule(const dinero_shielded_v2_plan*, dinero_shielded_v2_capsule*);
/* One use, also when proving fails. */
int32_t dinero_shielded_v2_funding_prove(dinero_shielded_v2_plan*, const dinero_shielded_v2_funding_context*,
                                        dinero_shielded_v2_bundle*);
int32_t dinero_shielded_v2_funding_free(dinero_shielded_v2_plan*);
#ifdef __cplusplus
}
#endif
#endif
