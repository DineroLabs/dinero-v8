/* Run the same public wire vectors through the desktop, iOS and Android wallet ABI. */
#include "dinero_shielded_v2.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t genesis[32] = {
    0x6f,0xb7,0x28,0x15,0xae,0x47,0xa0,0x82,0xff,0x3b,0x0f,0x45,0x24,0x6c,0x92,0x88,
    0x88,0xc0,0xd0,0x0e,0xf4,0x3f,0x23,0x2c,0x7e,0xf2,0xab,0x36,0x1c,0,0,0
};
static const uint32_t upgrade = 0x32304e44; /* LE ASCII DN02 */
static const uint8_t regtest = 2;
static const char *receiver = "rdinsh1qfcweff9rgr7xzpfl9zmqmadq60nlqsuqzzza0xuawd47k0yhqwrdemrt37wxkmvgvlq4rc332mgh";

static int check(const char *path, uint8_t seed_byte, uint64_t received, int check_address) {
    uint8_t seed[32], fvk[96];
    char addr[91];
    memset(seed, seed_byte, sizeof(seed));
    if (dinero_shielded_v2_viewing_key(seed, sizeof(seed), 0, fvk) ||
        dinero_shielded_v2_receive_address(fvk, regtest, 0, addr)) return 1;
    if (check_address && strcmp(addr, receiver)) return 2;
    uint8_t bytes[100000];
    FILE *f = fopen(path, "rb");
    if (!f) return 3;
    size_t size = fread(bytes, 1, sizeof(bytes), f);
    int complete = feof(f) && !ferror(f);
    fclose(f);
    if (!complete) return 4;
    dinero_shielded_v2_receipt receipt;
    if (dinero_shielded_v2_inspect(bytes, size, regtest, genesis, upgrade, fvk, &receipt)) return 5;
    if (receipt.fee != 100 || receipt.received != received || receipt.received_notes != 1 ||
        receipt.reserved != 0) return 6;
    dinero_shielded_v2_receipt previous = receipt;
    if (!dinero_shielded_v2_inspect(bytes, size, 0, genesis, upgrade, fvk, &receipt) ||
        memcmp(&previous, &receipt, sizeof(receipt))) return 7;
    return 0;
}

/* A fixture witness contains two LE u32s, the selected anchor, then 32 siblings. */
static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static size_t read_file(const char *path, uint8_t *out, size_t capacity) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(out, 1, capacity, f);
    int ended = fgetc(f) == EOF && !ferror(f);
    fclose(f);
    return ended ? n : 0;
}

static int build_and_scan(const char *source, const char *witness_path, uint8_t kind,
                          uint8_t seed_byte, uint8_t recipient_seed, uint64_t amount) {
    uint8_t frame[100000], path[1064], seed[32], dest_seed[32], fvk[96];
    dinero_shielded_v2_witness input = {0};
    dinero_shielded_v2_payment output = {0};
    dinero_shielded_v2_build_request request = {0};
    dinero_shielded_v2_transaction built;
    dinero_shielded_v2_receipt receipt;
    memset(seed, seed_byte, sizeof(seed));
    memset(dest_seed, recipient_seed, sizeof(dest_seed));
    if (dinero_shielded_v2_viewing_key(dest_seed, sizeof(dest_seed), 0, fvk) ||
        dinero_shielded_v2_receive_address(fvk, regtest, 0, output.address)) return 9;
    input.source_len = read_file(source, frame, sizeof(frame));
    if (!input.source_len || read_file(witness_path, path, sizeof(path)) != sizeof(path)) return 10;
    input.source = frame;
    input.index = le32(path);
    input.position = le32(path + 4);
    memcpy(request.anchor, path + 8, 32);
    memcpy(input.siblings, path + 40, sizeof(input.siblings));
    output.amount = amount;
    request.seed = seed;
    request.seed_len = sizeof(seed);
    request.network = regtest;
    request.kind = kind;
    memcpy(request.genesis, genesis, sizeof(genesis));
    request.upgrade = upgrade;
    request.fee = 100;
    request.inputs = &input;
    request.input_count = 1;
    request.outputs = &output;
    request.output_count = 1;
    built.len = 0;
    /* A mismatching host anchor must fail before publishing transaction bytes. */
    request.anchor[0] ^= 1;
    if (!dinero_shielded_v2_build(&request, &built) || built.len != 0) return 11;
    request.anchor[0] ^= 1;
    if (dinero_shielded_v2_build(&request, &built)) return 12;
    if (dinero_shielded_v2_inspect(built.bytes, built.len, regtest, genesis, upgrade, NULL, &receipt) ||
        receipt.received || receipt.received_notes || receipt.fee != 100) return 13;
    if (dinero_shielded_v2_inspect(built.bytes, built.len, regtest, genesis, upgrade, fvk, &receipt) ||
        receipt.received != amount || receipt.received_notes != 1) return 14;
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 6) return 8;
    int rc = check(argv[1], 0x42, 4900, 1);
    if (rc == 0) rc = check(argv[2], 0x22, 4800, 0);
    if (rc == 0) rc = build_and_scan(argv[3], argv[4], 1, 0x31, 0x42, 7000);
    if (rc == 0) rc = build_and_scan(argv[1], argv[5], 2, 0x42, 0x22, 4800);
    if (rc == 0) puts("Verified vectors, created a private migration and payment, and recovered both values with the recipient key.");
    else fprintf(stderr, "wallet ABI check %d failed\n", rc);
    return rc;
}
