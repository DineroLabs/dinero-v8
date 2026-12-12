// Qualification-only client of the production C ABI. All inputs use public regtest keys.
#include "orchard_backend_ffi.h"
#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

using Bytes = std::vector<uint8_t>;
namespace fs = std::filesystem;

static void require(bool value, const char* what) {
    if (!value) throw std::runtime_error(what);
}

static Bytes read_bytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(file.is_open(), "missing input");
    return Bytes(std::istreambuf_iterator<char>(file), {});
}

static void verify(const fs::path& dir, const std::string& name, const Bytes& owner,
                   const Bytes& stranger, int64_t balance, uint64_t amount, uint8_t memo) {
    const auto bytes = read_bytes(dir / (name + ".bundle"));
    auto digest = read_bytes(dir / (name + ".digest"));
    require(digest.size() == 32 && owner.size() == 96 && stranger.size() == 96, "fixture length");
    DineroOrchardHandle* handle = nullptr;
    require(dinero_orchard_decode_v1(bytes.data(), bytes.size(), &handle) == 0, "decode");
    DineroOrchardFacts facts{};
    require(dinero_orchard_facts_v1(handle, &facts) == 0 && facts.action_count == 2, "facts");
    require(dinero_orchard_verify_v1(handle, digest.data(), balance) == 0, "proof and signatures");
    digest[0] ^= 1;
    require(dinero_orchard_verify_v1(handle, digest.data(), balance) != 0, "wrong signing digest accepted");
    unsigned received = 0;
    for (uint32_t i = 0; i < facts.action_count; ++i) {
        DineroOrchardNote* note = nullptr;
        require(dinero_orchard_receive_note_v1(handle, stranger.data(), 0, i, &note) == 0 && !note,
                "foreign key decrypted a note");
        require(dinero_orchard_receive_note_v1(handle, owner.data(), 0, i, &note) == 0, "decrypt");
        if (!note) continue;
        DineroOrchardNoteFacts decoded{};
        require(dinero_orchard_note_facts_v1(note, &decoded) == 0, "note facts");
        require(decoded.amount == amount && std::all_of(std::begin(decoded.memo), std::end(decoded.memo),
                    [memo](auto byte) { return byte == memo; }), "wrong amount or memo");
        require(dinero_orchard_note_free_v1(note) == 0, "free note");
        ++received;
    }
    require(received == 1, "expected one owned note");
    require(dinero_orchard_free_v1(handle) == 0, "free bundle");
}

static void identity(const Bytes& seed) {
    DineroOrchardWalletKeys* keys = nullptr;
    std::array<uint8_t, 96> fvk{};
    require(dinero_orchard_wallet_keys_v1(seed.data(), seed.size(), 0, &keys) == 0, "ZIP32 account zero");
    require(dinero_orchard_wallet_fvk_v1(keys, fvk.data()) == 0, "export fixed public-test FVK");
    DineroOrchardViewingKeyText text{};
    require(dinero_orchard_viewing_key_encode_v1(fvk.data(), 2, &text) == 0, "encode regtest FVK");
    std::cout.write(reinterpret_cast<const char*>(text.text), text.length) << '\n';
    for (uint8_t scope : {0, 1}) {
        std::array<uint8_t, 11> index{};
        std::array<uint8_t, 43> receiver{};
        DineroOrchardAddressText address{};
        require(dinero_orchard_wallet_receiver_v1(fvk.data(), scope, index.data(), receiver.data()) == 0,
                "derive receive/change at index zero");
        require(dinero_orchard_address_encode_v1(receiver.data(), 2, &address) == 0, "encode regtest address");
        std::cout.write(reinterpret_cast<const char*>(address.text), address.length) << '\n';
        if (scope == 1) {
            for (auto byte : receiver)
                std::cout << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(byte);
            std::cout << '\n';
        }
    }
    require(dinero_orchard_wallet_free_v1(keys) == 0, "free keys");
}

int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string(argv[1]) == "identity") {
            identity(read_bytes(argv[2]));
            return 0;
        }
        require(argc == 4 && std::string(argv[1]) == "verify", "expected verify DIR PRODUCER");
        const fs::path dir(argv[2]);
        const auto sender = read_bytes(dir / "combined-sender.fvk");
        const auto recipient = read_bytes(dir / "combined-recipient.fvk");
        const std::string producer(argv[3]);
        require(producer == "upstream" || producer == "vendored" || producer == "historical", "producer");
        const uint8_t marker = producer == "upstream" ? 51 : producer == "vendored" ? 52 : 0;
        verify(dir, "combined-shield", sender, recipient, -5000, 5000, marker);
        verify(dir, "combined-spend", recipient, sender, 500, 4500, marker ? marker + 1 : 0);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
