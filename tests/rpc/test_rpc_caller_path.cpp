// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// File paths in RPC requests: where hwallet.* and seeder.start may write and
// what they may run. The wallet, forest and snapshot commands use the same
// helper; tests/integration/test_rpc_file_paths.py calls them on a live node.

#include "daemon/daemon_context.h"
#include "daemon/services/config_service.h"
#include "mining/block_assembler.h"
#include "rpc/caller_path.h"
#include "rpc/rpc_registry.h"
#include "rpc/rpc_seeder_handlers.h"
#include "wallet/psbt.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

namespace fs = std::filesystem;

namespace din::rpc {
din::Json exportpsbttofile_impl(const ExecutionContext& ctx, const din::Json& params);
din::Json importpsbtfromfile_impl(const ExecutionContext& ctx, const din::Json& params);
}

namespace {

std::string ReadAll(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void WriteAll(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

class RpcCallerPath : public ::testing::Test {
protected:
    void SetUp() override {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root = fs::canonical(fs::temp_directory_path()) / ("dinero-caller-path-" + std::to_string(stamp));
        // Like the default data directory, this one is itself hidden.
        datadir = root / ".node";
        fs::create_directories(datadir);
        daemon.config = std::make_shared<dinero::ConfigService>();
        daemon.config->Set("wallet.datadir", datadir.string());
        ctx.daemon = &daemon;
        psbt = dinero::CreatePSBT({{std::string(63, '0') + "1", 0}}, {}).ToBase64();
    }
    void TearDown() override {
        dinero::rpc::HandleSeederStop(daemon.config.get());
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    din::Json Export(const fs::path& path, const std::string& descriptor = {}) {
        din::Json p;
        p["psbt"] = psbt;
        p["filepath"] = path.string();
        if (!descriptor.empty()) p["descriptor"] = descriptor;
        return din::rpc::exportpsbttofile_impl(ctx, p);
    }
    din::Json Import(const fs::path& path) {
        din::Json p;
        p["filepath"] = path.string();
        return din::rpc::importpsbtfromfile_impl(ctx, p);
    }
    din::Json Seeder(const char* key, const fs::path& path) {
        din::Json p(Json::objectValue);
        p[key] = path.string();
        return dinero::rpc::HandleSeederStart(daemon.config.get(), p);
    }
    fs::path root, datadir;
    DaemonContext daemon;
    ExecutionContext ctx;
    std::string psbt;
};

TEST_F(RpcCallerPath, AnOrdinaryExportCanBeRepeatedAndReadBack) {
    for (const fs::path& path : {root / "card" / "unsigned.psbt", root / "UNSIGNED.PSBT", datadir / "out.psbt"}) {
        for (int round = 0; round < 2; ++round) {
            const auto reply = Export(path, "tr(key)");
            ASSERT_FALSE(reply.isMember("error")) << path << " round " << round << ": " << reply.toStyledString();
            EXPECT_EQ(reply["result"]["filepath"].asString(), path.string());
            EXPECT_TRUE(fs::exists(path.parent_path() / (path.stem().string() + ".txt")));
        }
        const auto back = Import(path);
        ASSERT_FALSE(back.isMember("error")) << back.toStyledString();
        EXPECT_EQ(back["result"]["psbt"].asString(), psbt);
    }
}

TEST_F(RpcCallerPath, AnExportStaysOutOfHiddenPlacesAndOtherFiles) {
    fs::create_directories(root / "plain");
    WriteAll(root / "plain" / "notes.psbt", "something else");
    for (const fs::path& path : {
             datadir / ".hidden" / "a.psbt", root / ".hidden" / "a.psbt", datadir / ".a.psbt",
             root / "plain" / ".." / ".hidden" / "a.psbt", root / "plain" / "a", root / "plain" / "a.conf",
             root / "plain" / "notes.psbt", root / "plain" / "a\nb.psbt"}) {
        const auto reply = Export(path);
        EXPECT_TRUE(reply.isMember("error")) << path;
    }
    EXPECT_FALSE(fs::exists(datadir / ".hidden"));
    EXPECT_FALSE(fs::exists(root / ".hidden"));
    EXPECT_FALSE(fs::exists(root / "plain" / "a"));
    EXPECT_FALSE(fs::exists(root / "plain" / "a.conf"));
    EXPECT_EQ(ReadAll(root / "plain" / "notes.psbt"), "something else");
}

TEST_F(RpcCallerPath, TheDescriptionFileKeepsToItsLinesAndReplacesNothingElse) {
    const auto reply = Export(root / "a.psbt", "tr(key)\nextra line\r\nanother");
    ASSERT_FALSE(reply.isMember("error")) << reply.toStyledString();
    const std::string text = ReadAll(root / "a.txt");
    EXPECT_NE(text.find("Descriptor: tr(key) extra line  another\n"), std::string::npos) << text;
    EXPECT_EQ(text.find("\nextra line"), std::string::npos) << text;

    WriteAll(root / "b.txt", "my notes");
    const auto beside = Export(root / "b.psbt", "tr(key)");
    ASSERT_FALSE(beside.isMember("error")) << beside.toStyledString();
    EXPECT_EQ(ReadAll(root / "b.txt"), "my notes");
    EXPECT_FALSE(beside["result"].isMember("metadata_file"));
    EXPECT_TRUE(beside["result"].isMember("metadata_error"));
}

TEST_F(RpcCallerPath, AnImportReadsOnlyOrdinaryPsbtFiles) {
    ASSERT_FALSE(Export(root / "a.psbt").isMember("error"));
    fs::create_directories(root / ".hidden");
    fs::copy_file(root / "a.psbt", root / ".hidden" / "a.psbt");
    fs::copy_file(root / "a.psbt", root / "a.bin");
    EXPECT_FALSE(Import(root / "a.psbt").isMember("error"));
    EXPECT_TRUE(Import(root / ".hidden" / "a.psbt").isMember("error"));
    EXPECT_TRUE(Import(root / "a.bin").isMember("error"));
    EXPECT_TRUE(Import(root / "missing.psbt").isMember("error"));
}

#ifndef _WIN32
TEST_F(RpcCallerPath, LinksAreJudgedByWhereTheyLead) {
    ASSERT_FALSE(Export(root / "real.psbt").isMember("error"));
    fs::create_directories(root / ".hidden");
    fs::create_directory_symlink(root / ".hidden", root / "folder");
    fs::create_symlink(root / "real.psbt", root / "link.psbt");
    fs::create_symlink(root / "nowhere.psbt", root / "dangling.psbt");
    EXPECT_TRUE(Export(root / "folder" / "a.psbt").isMember("error"));
    EXPECT_TRUE(Export(root / "link.psbt").isMember("error"));
    EXPECT_TRUE(Export(root / "dangling.psbt").isMember("error"));
    EXPECT_TRUE(Import(root / "link.psbt").isMember("error"));
    EXPECT_FALSE(fs::exists(root / ".hidden" / "a.psbt"));
    EXPECT_FALSE(fs::exists(root / "nowhere.psbt"));
}

TEST_F(RpcCallerPath, TheSeederRunsWithFilesInItsOwnFolder) {
    daemon.config->Set("seeder.binary", "/bin/echo");
    for (const char* key : {"state_path", "output_path", "log_path"}) {
        const auto reply = Seeder(key, datadir / "seeder" / "mine.txt");
        EXPECT_FALSE(reply.isMember("error")) << key << ": " << reply.toStyledString();
        // Let it finish by itself; a stop could come before it opens its log.
        for (int i = 0; i < 500 && dinero::rpc::HandleSeederStatus(daemon.config.get())["running"].asBool(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        dinero::rpc::HandleSeederStop(daemon.config.get());
    }
    const std::string log = ReadAll(datadir / "seeder" / "mine.txt");  // of the last run
    EXPECT_NE(log.find("--state=" + (datadir / "seeder" / "peers.state").string()), std::string::npos) << log;
}

TEST_F(RpcCallerPath, TheSeederDoesNotFollowALinkOutOfItsFolder) {
    daemon.config->Set("seeder.binary", "/bin/echo");
    fs::create_directories(datadir / "seeder");
    fs::create_symlink(root / "elsewhere.log", datadir / "seeder" / "seeder.log");
    EXPECT_TRUE(dinero::rpc::HandleSeederStart(daemon.config.get(), din::Json(Json::objectValue)).isMember("error"));
    EXPECT_FALSE(fs::exists(root / "elsewhere.log"));
}

TEST_F(RpcCallerPath, TheSeederProgramIsNeverTakenFromTheDataDirectory) {
    fs::create_directories(datadir / "tools");
    fs::copy_file("/bin/echo", datadir / "tools" / "seeder");
    fs::create_symlink(datadir / "tools" / "seeder", root / "link");
    fs::create_symlink("/bin/echo", datadir / "tools" / "out");
    for (const fs::path& binary : {datadir / "tools" / "seeder", root / "link", datadir / "tools" / "out",
                                   root / "x" / ".." / ".node" / "tools" / "seeder"}) {
        daemon.config->Set("seeder.binary", binary.string());
        const auto reply = dinero::rpc::HandleSeederStart(daemon.config.get(), din::Json(Json::objectValue));
        ASSERT_TRUE(reply.isMember("error")) << binary << ": " << reply.toStyledString();
        EXPECT_NE(reply["error"]["message"].asString().find("outside the data directory"), std::string::npos)
            << reply.toStyledString();
        dinero::rpc::HandleSeederStop(daemon.config.get());
    }
    EXPECT_FALSE(fs::exists(datadir / "seeder"));
}
#endif

TEST_F(RpcCallerPath, TheSeederRefusesFilesOutsideItsFolder) {
#ifdef _WIN32
    daemon.config->Set("seeder.binary", "C:\\Windows\\System32\\cmd.exe");
#else
    daemon.config->Set("seeder.binary", "/bin/echo");
#endif
    for (const char* key : {"state_path", "output_path", "log_path"}) {
        for (const fs::path& path : {root / "other" / "a.txt", datadir / "a.txt", datadir / "seeder" / ".." / "a.txt",
                                     datadir / "seeder" / ".a.txt", datadir / "seeder"}) {
            const auto reply = Seeder(key, path);
            EXPECT_TRUE(reply.isMember("error")) << key << " " << path << ": " << reply.toStyledString();
            dinero::rpc::HandleSeederStop(daemon.config.get());
        }
    }
    EXPECT_FALSE(fs::exists(root / "other"));
    EXPECT_FALSE(fs::exists(datadir / "a.txt"));
}

TEST_F(RpcCallerPath, SnapshotToolsMayUseAHiddenDatNameButNoHiddenFolder) {
    using dinero::rpc::HiddenName;
    using dinero::rpc::ResolveNewFile;
    const std::string dir = datadir.string();
    fs::create_directories(datadir / "snapshots");
    // packaging/snapshot/capture_boundary_v5.py and scripts/assumeutxo/generate_snapshot.sh
    EXPECT_TRUE(ResolveNewFile((datadir / "snapshots" / ".boundary-v5-1.dat").string(), dir, HiddenName::AllowDat));
    EXPECT_TRUE(ResolveNewFile((root / ".utxo-snapshot-regtest-1.dat").string(), dir, HiddenName::AllowDat));
    EXPECT_FALSE(ResolveNewFile((datadir / "snapshots" / ".boundary-v5-1.dat").string(), dir));
    EXPECT_FALSE(ResolveNewFile((datadir / ".profile").string(), dir, HiddenName::AllowDat));
    EXPECT_FALSE(ResolveNewFile((datadir / ".x" / "a.dat").string(), dir, HiddenName::AllowDat));
    // The exemption is for the data directory's own location only.
    EXPECT_TRUE(ResolveNewFile((datadir / "a.dat").string(), dir + "/"));
    EXPECT_FALSE(ResolveNewFile((datadir / "a.dat").string(), (root / "other").string()));
    EXPECT_FALSE(ResolveNewFile((root / ".node2" / "a.dat").string(), dir));
    EXPECT_FALSE(ResolveNewFile("", dir));
    EXPECT_FALSE(ResolveNewFile((datadir / "snapshots").string() + "/", dir));
}

}  // namespace
