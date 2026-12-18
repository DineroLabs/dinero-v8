#include "consensus/chainparams.h"
#include "daemon/genesis_init.hpp"
#include "consensus/shielded/anchor_history.h"
#include "consensus/shielded/commitment_tree.h"
#include "../storage/shielded_store_fixture.h"
#include "storage/block_storage.h"
#include "storage/chain_db.h"
#include "wallet/utxo_index.h"

#include <filesystem>
#include <iostream>
#include <stdexcept>

namespace {
// Isolate READY detection from the legacy layout that chain.init creates.
void CreateReadyFixture(const std::filesystem::path& path) {
    namespace fixture = shielded_store_fixture;
    if (!std::filesystem::create_directory(path))
        throw std::runtime_error("expected a new fixture database");
    auto families = fixture::legacy;
    families.push_back(fixture::shielded);
    fixture::Raw db(path, families);
    const uint32_t version = 4;
    db.put("meta", "schema_version", std::string(reinterpret_cast<const char*>(&version), sizeof(version)));
    db.put("meta", "storage_layout_v1", fixture::ready);
    dinero::consensus::shielded::CommitmentTree tree;
    const auto frontier = tree.SerializeFrontier();
    const auto anchors = dinero::consensus::shielded::AnchorHistory{}.SerializePersistenceBytes();
    db.put(fixture::shielded, "Mshielded_frontier", std::string(frontier.begin(), frontier.end()));
    db.put(fixture::shielded, "Mshielded_anchor_history", std::string(anchors.begin(), anchors.end()));
    const auto genesis = dinero::uint256::FromHexUnsafe(dinero::Params().genesis_hash);
    const auto root = tree.Root();
    std::string marker(4, '\0');
    marker.append(reinterpret_cast<const char*>(genesis.data), 32);
    marker.append(reinterpret_cast<const char*>(root.data()), root.size());
    marker.append(16, '\0');
    db.put("meta", "shielded_tip", marker);
}
}

int main(int argc, char** argv) {
    try {
        if (argc != 2 && argc != 3)
            throw std::runtime_error("expected an isolated data directory and optional old snapshot height");
        dinero::SelectParams(dinero::Chain::MAINNET);
        const std::filesystem::path blockchain = std::filesystem::path(argv[1]) / "blockchain";
        std::filesystem::create_directories(blockchain);

        const bool ready = argc == 3 && std::string(argv[2]) == "ready";
        if (ready) CreateReadyFixture(blockchain / "chaindb");
        dinero::ChainDB chain;
        if (chain.init(blockchain / "chaindb") != dinero::Status::Ok)
            throw std::runtime_error("could not initialize mainnet ChainDB");
        dinero::BlockStorage blocks;
        if (blocks.init(blockchain) != dinero::Status::Ok ||
            !dinero::InitializeGenesis(&chain, &blocks, nullptr))
            throw std::runtime_error("could not initialize mainnet genesis");
        dinero::UTXOIndex index((blockchain / "utxo").string());
        if (!index.Initialize()) throw std::runtime_error("could not initialize v2 wallet index");
        if (argc == 3 && !ready) {
            const std::string height = argv[2];
            if ((height != "99677" && height != "148375") ||
                !index.SetMetadata("assumeutxo_lc_base_height", height))
                throw std::runtime_error("could not mark an allowed old snapshot height");
        }
        std::cout << "PASS isolated mainnet v2 wallet index fixture\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
