// Test transport for the linked production C ABI, plus a read-only observation
// of the retired ChainDB pointer (never dereferenced).
// Replies use a separate file because DaemonApp owns stdout/stderr logging.
#include "nodecore/nodecore_ffi.h"
#include "storage/chain_direct.h"
#include "daemon/daemon_app.h"
#include "daemon/datadir_guard.h"
#include "daemon/reopen_candidate_journal.h"
#include "daemon/daemon_context.h"
#include "daemon/services/wallet_service.h"
#include "daemon/services/mempool_service.h"
#include "daemon/services/rpc_service.h"
#include "daemon/http_rpc_server.h"
#include "consensus/dinero_shielded_release.h"
#include "consensus/chainparams.h"
#include "daemon/services/chainstate_service.h"
#include "daemon/block_acceptor.h"
#include "daemon/block_relay_manager.h"
#if DINERO_NODECORE_ORCHARD_RUNTIME
#include "daemon/runtime_block_reader.h"
#endif
#include "daemon/config.h"
#include "rpc/rpc_registry.h"
#include "util/hex.h"

#include <json/json.h>
#include <atomic>
#include <thread>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <filesystem>
#include <future>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#ifdef DINERO_TEST_SDK_ACTIVATION_SUBJECT
Json::Value SdkActivationTestState();
Json::Value SdkActivationRecoveryBudget(const Json::Value&);
Json::Value SdkActivationHoldReplay(const Json::Value&);
Json::Value SdkActivationSetProof(const Json::Value&);
void InstallSdkActivationTestEvents();
#endif

struct HttpRpcRequestTestAccess {
    static Json::Value Dispatch(HttpRpcServer& server,const std::string& method,const Json::Value& params){
        Json::Value request;request["jsonrpc"]="2.0";request["id"]=84;request["method"]=method;request["params"]=params;
        return server.process_rpc_call(request);
    }
};

namespace {
using namespace std::chrono_literals;

Json::Value Parse(const std::string& text) {
    Json::Value value;
    Json::CharReaderBuilder reader;
    std::string error;
    std::istringstream input(text);
    if (!Json::parseFromStream(reader, input, &value, &error)) {
        throw std::runtime_error(error);
    }
    return value;
}

std::string Encode(const Json::Value& value) {
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    return Json::writeString(writer, value);
}

Json::Value Owned(char* text) {
    if (!text) return Json::Value();
    const std::string copy(text);
    nodecore_free_string(text);
    return Parse(copy);
}

struct ShutdownBarrier {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool released = false;
    bool timed_out = false;
    bool probe_reentry = false;
    std::string datadir;
    int32_t reentrant_stop = 0;
    int32_t reentrant_start = 0;
    int32_t reentrant_begin = 0;

    static void Callback(int32_t event, const char*, void* context) {
        if (event != NODECORE_EVENT_SHUTDOWN) return;
        auto& gate = *static_cast<ShutdownBarrier*>(context);
        if (gate.probe_reentry) {
            // These new entry-point guards must return before taking the
            // mutex held by the operation joining this callback's thread.
            gate.reentrant_stop = nodecore_stop();
            gate.reentrant_start = nodecore_start(gate.datadir.c_str(), "{}");
            char* token = nullptr;
            gate.reentrant_begin = nodecore_maintenance_begin(gate.datadir.c_str(), "inspect-unchanged-v1", &token);
            nodecore_free_string(token);
        }
        std::unique_lock<std::mutex> lock(gate.mutex);
        gate.entered = true;
        gate.changed.notify_all();
        // Always release, including a broken test driver.
        if (!gate.changed.wait_for(lock, 10s, [&] { return gate.released; })) {
            gate.timed_out = true;
        }
    }
};

Json::Value LegacyRelayReadiness(const Json::Value& request) {
    auto* context = DaemonContext::instance();
    const auto rpc = context ? std::dynamic_pointer_cast<dinero::RPCService>(context->rpc) : nullptr;
    const auto chain = context ? std::dynamic_pointer_cast<dinero::ChainstateService>(context->chainstate) : nullptr;
    const auto relay = context ? context->block_relay : nullptr;
    if (!rpc || !rpc->GetHttpServer() || !chain || !relay || dinero::Params().orchard_activation_height <= 1) {
        throw std::runtime_error("legacy relay fixture requires actual pre-Orchard services");
    }
    struct Gate {
        std::mutex mutex;
        std::condition_variable changed;
        bool entered = false, released = false, timed_out = false;
        std::vector<std::string> commands;
    };
    auto gate = std::make_shared<Gate>();
    // Hold only the real relay's external transport, never a consensus/read
    // implementation. A bounded shared barrier remains safe until node stop.
    relay->SetSendMessageCallback([gate](const auto&, const auto& command, const auto&) {
        std::unique_lock<std::mutex> lock(gate->mutex);
        gate->commands.push_back(command);
        gate->entered = true;
        gate->changed.notify_all();
        if (!gate->changed.wait_for(lock, 10s, [&] { return gate->released; })) gate->timed_out = true;
    });
    auto accepted = std::async(std::launch::async, [hex = request["block_hex"].asString()] {
        return dinero::BlockAcceptor::AcceptBlockFromRPC(hex, "isolated-blocked-legacy-relay");
    });
    Json::Value result;
    {
        std::unique_lock<std::mutex> lock(gate->mutex);
        result["relay_entered"] = gate->changed.wait_for(lock, 10s, [&] { return gate->entered; });
    }
    auto balance = std::async(std::launch::async, [&] {
        return HttpRpcRequestTestAccess::Dispatch(*rpc->GetHttpServer(), "getbalance", Json::Value(Json::arrayValue));
    });
    auto commitment = std::async(std::launch::async, [&] {
        return HttpRpcRequestTestAccess::Dispatch(*rpc->GetHttpServer(), "getutreexocommitment", Json::Value(Json::arrayValue));
    });
    result["balance_finished_during_relay"] = balance.wait_for(2s) == std::future_status::ready;
    result["commitment_finished_during_relay"] = commitment.wait_for(2s) == std::future_status::ready;
    result["acceptance_waits_for_relay"] = accepted.wait_for(0ms) == std::future_status::timeout;
    {
        std::lock_guard<std::mutex> lock(gate->mutex);
        gate->released = true;
        gate->changed.notify_all();
    }
    const auto disposition = accepted.get();
    result["accepted"] = disposition.accepted();
    result["accept_reason"] = disposition.reason;
    result["balance"] = balance.get();
    result["commitment"] = commitment.get();
    result["relay_timed_out"] = gate->timed_out;
    result["relay_commands"] = Json::Value(Json::arrayValue);
    for (const auto& command : gate->commands) result["relay_commands"].append(command);
    result["selected_height"] = chain->getBlockHeight();
    return result;
}

Json::Value StopAtCallback(const Json::Value& request) {
    ShutdownBarrier gate;
    gate.probe_reentry = request["op"] == "maintenance_at_callback";
    gate.datadir = request["datadir"].asString();
    char* token = nullptr;
    nodecore_set_event_callback(ShutdownBarrier::Callback, &gate);
    auto stopped = std::async(std::launch::async, [&] {
        return gate.probe_reentry
            ? nodecore_maintenance_begin(gate.datadir.c_str(), "inspect-unchanged-v1", &token)
            : nodecore_stop();
    });
    Json::Value result;
    {
        std::unique_lock<std::mutex> lock(gate.mutex);
        result["callback_entered"] = gate.changed.wait_for(lock, 10s, [&] { return gate.entered; });
    }
    result["running_during_callback"] = nodecore_is_running();
    result["stop_waits_for_callback"] = stopped.wait_for(100ms) == std::future_status::timeout;
    std::future<int32_t> restarted;
    if (request.isMember("restart_datadir")) {
        const auto path = request["restart_datadir"].asString();
        const auto config = Encode(request["config"]);
        std::promise<void> attempted;
        auto attempt = attempted.get_future();
        restarted = std::async(std::launch::async, [ready = std::move(attempted), path, config]() mutable {
            ready.set_value();
            return nodecore_start(path.c_str(), config.c_str());
        });
        result["start_attempted"] = attempt.wait_for(10s) == std::future_status::ready;
        result["start_waits_for_stop"] = restarted.wait_for(100ms) == std::future_status::timeout;
    }
    {
        std::lock_guard<std::mutex> lock(gate.mutex);
        gate.released = true;
        gate.changed.notify_all();
    }
    result["stop_result"] = stopped.get();
    if (gate.probe_reentry) {
        result["token"] = token ? Json::Value(token) : Json::Value();
        nodecore_free_string(token);
        result["reentrant_stop"] = gate.reentrant_stop;
        result["reentrant_start"] = gate.reentrant_start;
        result["reentrant_begin"] = gate.reentrant_begin;
    }
    if (restarted.valid()) result["restart_result"] = restarted.get();
    nodecore_set_event_callback(nullptr, nullptr);
    result["callback_timed_out"] = gate.timed_out;
    return result;
}

// Real offline DaemonApp bootstrap, stopped BEFORE its second (migrating)
// Init. Supplies a nine-family genesis cohort without test writes to ChainDB.
Json::Value LegacyStorageFixture(const std::string& path) {
    if (nodecore_is_running() || !std::filesystem::path(path).is_absolute() ||
        std::filesystem::exists(std::filesystem::path(path)/"blockchain"))
        throw std::runtime_error("legacy fixture requires a fresh isolated root");
    dinero::daemon::DatadirGuard guard;std::string error;
    if (!guard.Acquire(path,error)) throw std::runtime_error(error);
    dinero::SelectParams(dinero::Chain::MAINNET);
    std::vector<std::string> args{"legacy-storage-fixture", "--datadir="+guard.DataDir().string(),
        "--p2p.offline=1","--listen=0","--rpc.port=0","--wallet.socket.enable=0",
        "--lightning.oracles.enable=0","--sync-profile=mac_fullblock","--utreexo-stateless=0"};
    std::vector<char*> argv;for(auto& arg:args)argv.push_back(arg.data());
    dinero::DaemonApp app;app.SetLockedDatadir(guard);app.SetAutomaticStorageUpgrade(true);
    app.SetFreshStoreBootstrapOnly(true);
    if(!app.Init(int(argv.size()),argv.data())||!app.FreshStoreCreated()||!app.Start()||
        !app.PersistFreshStoreGenesisRecords())throw std::runtime_error("legacy fixture bootstrap failed");
    app.Stop();return 0;
}
#if DINERO_NODECORE_ORCHARD_RUNTIME
Json::Value CompletedActivationCold(const Json::Value& request){
    // Test executable ONLY: fixed isolated genuine-PoW fixture profile. No
    // production daemon option, public schedule or installed data is changed.
    if(nodecore_is_running())throw std::runtime_error("cold fixture requires unused process");
    struct Restore {dinero::ChainParams params;bool stateless;
        ~Restore(){dinero::MutableParams()=params;GetConfig().utreexo_stateless=stateless;}}
        restore{dinero::Params(),GetConfig().utreexo_stateless};
    dinero::SelectParams(dinero::Chain::REGTEST);auto& profile=dinero::MutableParams();
    profile.state_commitment_activation_height=UINT32_MAX;profile.regtest_enforce_pow=true;
    profile.sixty_second_activation_height=102;profile.orchard_activation_height=102;profile.orchard_branch_id=1;
    profile.shielded_activation_height=1;profile.shielded_epoch_reset_height=UINT32_MAX;
    profile.shielded_spend_auth_epoch_reset_height=UINT32_MAX;profile.orchard_catalog_commitment_activation_height=102;
    profile.state_commitment_burial_depth=1;
    if(dinero::consensus::StoredDataChecksum(profile)!=request["profile"].asString())throw std::runtime_error("cold fixture profile mismatch");
    const auto path=std::filesystem::path(request["datadir"].asString());
    if(!path.is_absolute()||!std::filesystem::is_directory(path/"blockchain"))throw std::runtime_error("cold fixture requires retained root");
    dinero::daemon::DatadirGuard guard;std::string error;if(!guard.Acquire(path,error))throw std::runtime_error(error);
    auto app=std::make_unique<dinero::DaemonApp>();app->SetLockedDatadir(guard);app->SetAutomaticStorageUpgrade(true);
    auto gate=std::make_shared<dinero::ReopenRpcGate>();auto receipt=app->PreparePendingReopen(guard,gate);
    std::vector<std::string> args{"completed-activation-cold-fixture","--regtest","--datadir="+guard.DataDir().string(),
        "--p2p.offline=1","--listen=0","--rpc.port=0","--wallet.socket.enable=0",
        "--lightning.oracles.enable=0","--sync-profile=ios_utreexo","--utreexo-stateless=1"};
    std::vector<char*> argv;for(auto& arg:args)argv.push_back(arg.data());
    if(!app->Init(int(argv.size()),argv.data()))throw std::runtime_error("completed activation App Init refused");
    if(!app->Start())throw std::runtime_error("completed activation App Start refused");
    Json::Value result;
    {const auto chain=std::dynamic_pointer_cast<dinero::ChainstateService>(app->GetContext().chainstate);
    if(!chain||!chain->GetActiveTip()||!chain->GetChainDB())throw std::runtime_error("cold actual service missing");
    const auto tip=chain->GetChainDB()->getTip(),anchor=chain->GetChainDB()->getValidatedTip();
    if(!tip.ok()||!anchor.ok())throw std::runtime_error("cold actual persisted selection missing");
    result["tip"]=tip->hash.GetHex();result["height"]=tip->height;
    result["validated_height"]=anchor->height;result["validated_hash"]=anchor->hash.GetHex();
    result["active_tip"]=chain->GetActiveTip()->hash.GetHex();result["profile"]=dinero::consensus::StoredDataChecksum(profile);
    if(request.get("origin_runtime",false).asBool()){
        const auto snapshot=chain->getUtreexoRpcSnapshot();
        if(!snapshot.ok()||!snapshot->compact||snapshot->block_hash!=tip->hash||snapshot->height!=unsigned(tip->height))
            throw std::runtime_error("actual selected-origin read-only snapshot refused");
        result["runtime_snapshot"]=true;
    }
    }
    if(receipt){result["named_wallet"]=receipt->WalletName();app->ResumeAfterInternalReopen(guard,*receipt);}
    {const auto rpc=std::dynamic_pointer_cast<dinero::RPCService>(app->GetContext().rpc);
    if(!rpc||!rpc->GetHttpServer())throw std::runtime_error("cold actual RPC dispatcher missing");
    Json::Value open(Json::arrayValue);open.append("handoff-named-owner");
    const auto opened=HttpRpcRequestTestAccess::Dispatch(*rpc->GetHttpServer(),"wallet.open",open);
    if(!opened["result"]["success"].asBool())throw std::runtime_error("cold named wallet.open refused without phrase: "+Encode(opened));
    result["named_wallet"]="handoff-named-owner";
    if(request.get("origin_runtime",false).asBool()){
        const auto chain=std::dynamic_pointer_cast<dinero::ChainstateService>(app->GetContext().chainstate);
        if(!chain||!chain->GetActiveTip())throw std::runtime_error("runtime selected service missing");
        const auto stored=chain->getRuntimeBlockByHash(chain->GetActiveTip()->hash);
        if(!stored.ok()||!(*stored)->IsOrchardProfile())throw std::runtime_error("runtime canonical body missing");
        Json::Value submit(Json::arrayValue);submit.append(util::hex((*stored)->Serialize()));
        const auto repeated=HttpRpcRequestTestAccess::Dispatch(*rpc->GetHttpServer(),"blockchain.submitblock",submit);
        // The real dispatcher normalizes ordinary null results to {} and
        // carries error:null on a successful response.
        if(!repeated["error"].isNull()||!repeated.isMember("result")||repeated["result"]!=Json::Value(Json::objectValue))
            throw std::runtime_error("actual selected-origin canonical ingress refused: "+Encode(repeated));
        result["canonical_ingress"]=true;
        Json::Value binding_request(Json::objectValue);binding_request["wallet_name"]="handoff-named-owner";
        const auto binding=HttpRpcRequestTestAccess::Dispatch(*rpc->GetHttpServer(),"wallet.orchard.getwalletbinding",binding_request);
        if(!binding["result"]["wallet_binding"].isString()||binding["result"]["wallet_binding"].asString().size()!=64)
            throw std::runtime_error("actual named wallet binding refused: "+Encode(binding));
        Json::Value recovery_request(Json::objectValue);recovery_request["wallet_binding"]=binding["result"]["wallet_binding"];
        const auto recovery=HttpRpcRequestTestAccess::Dispatch(*rpc->GetHttpServer(),"wallet.orchard.recoveraccount0",recovery_request);
        if(!recovery["result"]["complete"].asBool()||!recovery["result"].isMember("generated")||recovery["result"]["generated"].asBool())
            throw std::runtime_error("actual named account0 recovery refused: "+Encode(recovery));
        result["account0_recovered"]=true;result["generated"]=false;
        if(!chain||!chain->GetChainDB())throw std::runtime_error("account0 recovery lost chain database");
        const auto anchor=chain->GetChainDB()->getValidatedTip();
        if(!anchor.ok()||anchor->height!=0)
            throw std::runtime_error("account0 recovery changed original independent anchor");
    }
    }
    {const auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(app->GetContext().wallet);
     auto use=dinero::WalletService::AcquireWalletUse(wallet);result["wallet_open"]=bool(use);}
    app->Stop();app.reset();result["stopped"]=true;return result;
}
#else
Json::Value CompletedActivationCold(const Json::Value&){
    throw std::runtime_error("Completed activation requires the Orchard runtime");
}
#endif
Json::Value ActualAppReopen(const std::string& path,const std::string& mode={}){
    if(mode!=""&&mode!="prepare"&&mode!="cold"&&mode!="abandoned"&&mode!="prepared-exit"&&mode!="prepared-resume"&&mode!="published"&&mode!="published-exit")
        throw std::runtime_error("unknown reopen fixture mode");
    if(nodecore_is_running()||!std::filesystem::path(path).is_absolute()||
        (std::filesystem::exists(std::filesystem::path(path)/"blockchain")!=(mode=="cold")))
        throw std::runtime_error("reopen fixture needs a fresh isolated root");
    dinero::daemon::DatadirGuard guard;std::string error;
    if(!guard.Acquire(path,error))throw std::runtime_error(error);
    dinero::SelectParams(dinero::Chain::REGTEST);
    std::vector<std::string> args{"real-app-reopen-fixture","--regtest","--datadir="+guard.DataDir().string(),
        "--p2p.offline=1","--listen=0","--rpc.port=0","--wallet.socket.enable=0",
        "--lightning.oracles.enable=0","--sync-profile=mac_fullblock","--utreexo-stateless=0"};
    std::vector<char*> argv;for(auto& arg:args)argv.push_back(arg.data());
    auto initialize=[&](dinero::DaemonApp& app){
        app.SetLockedDatadir(guard);app.SetAutomaticStorageUpgrade(true);
        if(!app.Init(int(argv.size()),argv.data())||!app.Start())throw std::runtime_error("real reopen App startup failed");
    };
    auto call=[](dinero::DaemonApp& app,const std::string& method,const Json::Value& params){
        const auto rpc=std::dynamic_pointer_cast<dinero::RPCService>(app.GetContext().rpc);
        if(!rpc||!rpc->GetHttpServer())throw std::runtime_error("real App HTTP dispatcher missing");
        return HttpRpcRequestTestAccess::Dispatch(*rpc->GetHttpServer(),method,params);
    };
    auto gate=std::make_shared<dinero::ReopenRpcGate>();auto epoch=gate->Snapshot();
    std::unique_ptr<dinero::CoreReopenReceipt> receipt;
    std::shared_ptr<dinero::ReopenRpcGate::Pause> pause;
    auto reopened=std::make_unique<dinero::DaemonApp>();reopened->SetLockedDatadir(guard);
    Json::Value result;std::string selected_wallet;
    if(mode!="cold"){
    auto old=std::make_unique<dinero::DaemonApp>();initialize(*old);
    Json::Value restore;restore["name"]="reopen-owner";
    restore["mnemonic"]="abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon about";
    restore["rescan"]=false;
    if(!call(*old,"wallet.restore",restore)["result"]["success"].asBool())throw std::runtime_error("fixture named restore failed");
    gate=old->GetContext().reopen_rpc_gate;epoch=gate->Snapshot();
    pause=std::shared_ptr<dinero::ReopenRpcGate::Pause>(dinero::ReopenRpcGate::Begin(gate));
    receipt=old->CloseForInternalReopen(guard,pause);
    if(receipt->WalletName()!="reopen-owner"||gate->Allows(epoch))throw std::runtime_error("close did not fence/retain named wallet");
    auto pending=dinero::daemon::ReopenCandidateJournal::OpenPending(guard,selected_wallet);
    if(!pending||pending->Name()!=receipt->CandidateJournal()||selected_wallet!="reopen-owner")
        throw std::runtime_error("close did not durably select the exact named-wallet intent");
    old.reset(); // ALL raw forest/bridge/validation readers end before new Init.
    if(mode=="prepare"){
        result["pending_wallet"]=selected_wallet;result["pending_count"]=Json::UInt64(pending->Count());
        result["rpc_closed"]=!gate->Allows(gate->Snapshot());return result;
    }
    if(mode=="abandoned"){
        const auto held=gate->Snapshot();
        try{(void)reopened->PreparePendingReopen(guard,gate);result["live_token_refused"]=false;}
        catch(const std::logic_error&){result["live_token_refused"]=gate->Snapshot()==held;}
        receipt.reset();pause.reset();
        result["abandoned_gate_stays_closed"]=!gate->Allows(gate->Snapshot());
        receipt=reopened->PreparePendingReopen(guard,gate);
        if(!receipt)throw std::runtime_error("abandoned intent not recovered");
    }
    }else{
        // This path is invoked by a FRESH DRIVER PROCESS; no old receipt,
        // pause, wallet session, registry handle or context survives it.
        receipt=reopened->PreparePendingReopen(guard,gate);
        if(!receipt||receipt->WalletName()!="reopen-owner")throw std::runtime_error("cold pending wallet not recovered");
    }
    receipt->CheckBeforeInit(guard);
    reopened->GetContext().reopen_rpc_gate=receipt->Gate();initialize(*reopened);
    result["paused_queues_retryable"]=true;
    for(const auto* method:{"wallet.orchard.queueshield","wallet.orchard.queuespend","wallet.orchard.queuesend"}){
        const auto paused=call(*reopened,method,Json::Value(Json::objectValue));
        result["paused_queues_retryable"]=result["paused_queues_retryable"].asBool()&&
            paused["error"]["code"].asInt()==-28&&paused["error"]["data"]["retryable"].asBool()&&!paused.isMember("result");
    }
    const bool publishing=mode=="published"||mode=="published-exit";
    if(publishing){
        bool called=false;
        try{reopened->PublishPreparedReadmission(*receipt,[&]{called=true;});result["unprepared_publish_refused"]=false;}
        catch(const std::logic_error&){result["unprepared_publish_refused"]=!called&&!gate->Allows(gate->Snapshot());}
    }
    if(mode=="prepared-exit"||mode=="prepared-resume"||publishing){
        const auto prepared=reopened->PrepareReadmissionAfterInternalReopen(guard,*receipt);
        result["prepared_candidates"]=Json::UInt64(prepared.candidates);
        result["prepared_resolved"]=Json::UInt64(prepared.resolved);result["prepared_retained"]=Json::UInt64(prepared.retained);
        result["prepared_gate_closed"]=!gate->Allows(gate->Snapshot());
        const auto pending=dinero::daemon::ReopenCandidateJournal::OpenPending(guard,selected_wallet);
        result["prepared_exact_intent_retained"]=pending&&pending->Name()==receipt->CandidateJournal()&&selected_wallet==receipt->WalletName();
        {auto use=dinero::WalletService::AcquireWalletUse(std::dynamic_pointer_cast<dinero::WalletService>(reopened->GetContext().wallet));
         result["prepared_named_wallet"]=use->Wallet().getCurrentWalletName();}
        result["prepared_queues_retryable"]=true;
        for(const auto* method:{"wallet.orchard.queueshield","wallet.orchard.queuespend","wallet.orchard.queuesend"}){
            const auto paused=call(*reopened,method,Json::Value(Json::objectValue));
            result["prepared_queues_retryable"]=result["prepared_queues_retryable"].asBool()&&
                paused["error"]["code"].asInt()==-28&&paused["error"]["data"]["retryable"].asBool()&&!paused.isMember("result");
        }
        if(mode=="prepared-exit"){
            reopened->Stop();reopened.reset();return result;
        }
    }
    dinero::CoreReopenReceipt::Readmission admitted;
    if(publishing){
        auto foreign=std::make_unique<dinero::DaemonApp>();bool called=false;
        try{foreign->PublishPreparedReadmission(*receipt,[&]{called=true;});result["foreign_publish_refused"]=false;}
        catch(const std::logic_error&){result["foreign_publish_refused"]=!called&&!gate->Allows(gate->Snapshot());}
        foreign.reset();
        try{reopened->PublishPreparedReadmission(*receipt,[]{throw std::runtime_error("test host publication aborted");});
            result["throw_keeps_gate_closed"]=false;}
        catch(const std::runtime_error&){result["throw_keeps_gate_closed"]=!gate->Allows(gate->Snapshot());}
        reopened->PublishPreparedReadmission(*receipt,[&]{result["gate_closed_inside_publication"]=!gate->Allows(gate->Snapshot());});
        result["gate_open_after_publication"]=gate->Allows(gate->Snapshot());
        const auto pending=dinero::daemon::ReopenCandidateJournal::OpenPending(guard,selected_wallet);
        result["published_intent_retained"]=pending&&pending->Name()==receipt->CandidateJournal()&&selected_wallet=="reopen-owner";
        if(mode=="published-exit"){reopened->Stop();reopened.reset();return result;}
        reopened->ArchivePublishedReadmission(guard,*receipt);
    }else admitted=reopened->ResumeAfterInternalReopen(guard,*receipt);
    result["completed_intent_archived"]=!dinero::daemon::ReopenCandidateJournal::OpenPending(guard,selected_wallet);
    result["candidates"]=Json::UInt64(admitted.candidates);result["resolved"]=Json::UInt64(admitted.resolved);result["retained"]=Json::UInt64(admitted.retained);
    Json::Value open(Json::arrayValue);open.append("reopen-owner");const auto opened=call(*reopened,"wallet.open",open);
    result["wallet_open_without_phrase"]=opened["result"]["success"].asBool();
    result["wallet_name"]=opened["result"]["wallet_name"];result["stale_epoch_refused"]=!gate->Allows(epoch);
    try{(void)reopened->ResumeAfterInternalReopen(guard,*receipt);result["repeat_resume_refused"]=false;}
    catch(const std::logic_error&){result["repeat_resume_refused"]=true;}
    result["resumed_epoch_allowed"]=gate->Allows(gate->Snapshot());
    reopened->Stop();reopened.reset();return result;
}
Json::Value ReopenFences(){
    auto* context=DaemonContext::instance();
    if(!nodecore_is_running()||!context||!context->wallet||!context->mempool)
        throw std::runtime_error("real running Core required for fence probe");
    const auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(context->wallet);
    const auto pool=std::dynamic_pointer_cast<dinero::MempoolService>(context->mempool);
    Json::Value result;
    {auto use=dinero::WalletService::AcquireWalletUse(wallet);
     try{auto bad=dinero::WalletService::FenceForReopen(wallet,0ms);result["wallet_reentrant_refused"]=false;}
     catch(const std::exception&){result["wallet_reentrant_refused"]=true;}}
    {auto use=dinero::MempoolService::AcquirePoolUse(pool);
     try{auto bad=dinero::MempoolService::FenceForReopen(pool,0ms);result["pool_reentrant_refused"]=false;}
     catch(const std::exception&){result["pool_reentrant_refused"]=true;}}
    const auto wf=dinero::WalletService::FenceForReopen(wallet,100ms);
    const auto pf=dinero::MempoolService::FenceForReopen(pool,100ms);
    result["wallet_name"]=wallet->ReopenWalletName(*wf);unsigned count=0;
    try{(void)wallet->ReopenWalletName(*pf);result["foreign_fence_refused"]=false;}
    catch(const std::exception&){result["foreign_fence_refused"]=true;}
    pool->ForEachReopenCandidate(*pf,[&](const auto&){++count;});result["candidate_count"]=count;
    try{auto use=dinero::WalletService::AcquireWalletUse(wallet);result["wallet_gate_closed"]=false;}
    catch(const std::exception&){result["wallet_gate_closed"]=true;}
    try{auto use=dinero::MempoolService::AcquirePoolUse(pool);result["pool_gate_closed"]=false;}
    catch(const std::exception&){result["pool_gate_closed"]=true;}
    try{wallet->Stop();result["wallet_stop_requires_decision"]=false;}
    catch(const std::exception&){result["wallet_stop_requires_decision"]=true;}
    try{pool->Stop();result["pool_stop_requires_decision"]=false;}
    catch(const std::exception&){result["pool_stop_requires_decision"]=true;}
    // Abandoning both leases restores the exact prior owners, not new stores.
    return result;
}
Json::Value ReopenRpcPause(){
    auto* context=DaemonContext::instance();
    if(!nodecore_is_running()||!context||!context->wallet||!context->mempool)
        throw std::runtime_error("real running Core required for RPC pause probe");
    const auto gate=context->reopen_rpc_gate;
    const auto before=gate->Snapshot();Json::Value result;
    {
        const auto pause=dinero::ReopenRpcGate::Begin(gate);
        try{auto bad=dinero::ReopenRpcGate::Begin(gate);result["nested_refused"]=false;}
        catch(const std::logic_error&){result["nested_refused"]=true;}
        const auto wallet=std::dynamic_pointer_cast<dinero::WalletService>(context->wallet);
        const auto pool=std::dynamic_pointer_cast<dinero::MempoolService>(context->mempool);
        const auto wf=dinero::WalletService::FenceForReopen(wallet,100ms);
        const auto pf=dinero::MempoolService::FenceForReopen(pool,100ms);
        for(const auto* method:{"wallet.orchard.queueshield","wallet.orchard.queuespend","wallet.orchard.queuesend","getblockcount"}){
            char* reply=nodecore_rpc_call(method,"{}");result[method]=reply==nullptr;nodecore_free_string(reply);
        }
        // Both fences abort back to the SAME owners before the RPC pause ends.
    }
    result["stale_epoch_refused"]=!gate->Allows(before);
    result["resumed_epoch_allowed"]=gate->Allows(gate->Snapshot());
    // A deterministic complete pause/abort INSIDE dispatch must suppress an
    // otherwise semantic refusal even though admission has already reopened.
    if(!g_rpcRegistry.registerHandler("test.reopenepoch",[gate](const ExecutionContext&,const Json::Value&){
        {auto pause=dinero::ReopenRpcGate::Begin(gate);}
        Json::Value refused;refused["error"]="must not escape";refused["accepted"]=false;return refused;
    },"test"))throw std::runtime_error("pause probe registration refused");
    char* reply=nodecore_rpc_call("test.reopenepoch","{}");
    result["overlap_refusal_suppressed"]=reply==nullptr;nodecore_free_string(reply);
    return result;
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    std::ofstream replies(argv[1]);
    if (!replies) return 2;
    std::string line;
    while (std::getline(std::cin, line)) {
        Json::Value result;
        try {
            const auto request = Parse(line);
            const auto operation = request["op"].asString();
#ifdef DINERO_TEST_SDK_ACTIVATION_SUBJECT
            if(operation=="sdk_activation_events"){InstallSdkActivationTestEvents();result=true;}else
            if(operation=="sdk_activation_state")result=SdkActivationTestState();else
            if(operation=="sdk_activation_recovery_budget")result=SdkActivationRecoveryBudget(request);else
            if(operation=="sdk_activation_hold_replay")result=SdkActivationHoldReplay(request);else
            if(operation=="sdk_activation_set_proof")result=SdkActivationSetProof(request);else
#endif
            if (operation == "legacy_relay_readiness") {
                result=LegacyRelayReadiness(request);
            } else if (operation == "reopen_fences") {
                result = ReopenFences();
            } else if(operation=="completed_activation_cold") {
                result=CompletedActivationCold(request);
            } else if (operation == "actual_app_reopen") {
                result = ActualAppReopen(request["datadir"].asString(),request.get("mode","").asString());
            } else if (operation == "reopen_rpc_pause") {
                result = ReopenRpcPause();
            } else if (operation == "legacy_storage_fixture") {
                result = LegacyStorageFixture(request["datadir"].asString());
            } else if (operation == "start") {
                const auto path = request["datadir"].asString();
                const auto config = Encode(request["config"]);
                result = nodecore_start(path.c_str(), config.c_str());
            } else if (operation == "status_during_start") {
                // Poll status while nodecore_start is still running on another
                // thread: it must answer at once instead of waiting for the start.
                const auto path = request["datadir"].asString();
                const auto config = Encode(request["config"]);
                std::atomic<bool> done{false};
                int32_t start_result = 0;
                std::thread starter([&] { start_result = nodecore_start(path.c_str(), config.c_str()); done = true; });
                Json::Value sample;
                long long slowest_ms = 0;
                bool saw_starting = false;
                Json::Value starting_versions(Json::arrayValue);
                while (!done.load()) {
                    const auto begin = std::chrono::steady_clock::now();
                    char* raw = nodecore_get_status_json();
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - begin).count();
                    if (!done.load()) {
                        slowest_ms = std::max<long long>(slowest_ms, ms);
                        if (raw) {
                            sample = Parse(raw);
                            if (sample.get("starting", false).asBool()) {
                                saw_starting = true;
                                // Record each distinct version a busy reply carried (null if absent).
                                const auto version = sample.isMember("version") ? sample["version"] : Json::Value();
                                bool seen = false;
                                for (const auto& v : starting_versions) seen = seen || v == version;
                                if (!seen) starting_versions.append(version);
                            }
                        }
                    }
                    if (raw) nodecore_free_string(raw);
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                starter.join();
                result["start_result"] = start_result;
                result["slowest_status_ms_during_start"] = Json::Int64(slowest_ms);
                result["saw_starting"] = saw_starting;
                result["starting_versions"] = starting_versions;
                if (char* after = nodecore_get_status_json()) {
                    result["running_version"] = Parse(after).get("version", Json::Value());
                    nodecore_free_string(after);
                }
            } else if (operation == "stop") {
                result = nodecore_stop();
            } else if(operation=="watch_script"){
                std::vector<uint8_t> script;
                if(!util::unhex(request["script"].asString(),script)||script.empty()||script.size()>10000)
                    throw std::runtime_error("Invalid test watch script");
                result=nodecore_watch_script(script.data(),script.size(),"native-sdk-watch");
            } else if (operation == "stop_at_callback" || operation == "maintenance_at_callback") {
                result = StopAtCallback(request);
            } else if (operation == "maintenance_begin" || operation == "maintenance_resume") {
                char* token = nullptr;
                const auto path = request["datadir"].asString();
                const auto plan = request["plan"].asString();
                const auto id = request["operation_id"].asString();
                result["code"] = operation == "maintenance_begin"
                    ? nodecore_maintenance_begin(path.c_str(), plan.c_str(), &token)
                    : nodecore_maintenance_resume(path.c_str(), id.c_str(), &token);
                if (token) { result["token"] = token; nodecore_free_string(token); }
                else result["token"] = Json::Value();
            } else if (operation == "maintenance_finish") {
                const auto token = request["token"].asString();
                result = nodecore_maintenance_finish(token.c_str(), request["outcome"].asInt());
            } else if (operation == "maintenance_status") {
                const auto path = request["datadir"].asString();
                result = Owned(nodecore_maintenance_status(path.c_str()));
            } else if (operation == "status") {
                result = Owned(nodecore_get_status_json());
            } else if (operation == "legacy_chain_db_bound") {
                // Observe the legacy pointer without dereferencing possibly
                // freed storage. No production hook or fabricated DB involved.
                result = dinero::g_chain_db_direct != nullptr;
            } else if (operation == "rpc") {
                const auto method = request["method"].asString();
                const auto params = Encode(request["params"]);
                result = Owned(nodecore_rpc_call(method.c_str(), params.c_str()));
            } else {
                throw std::runtime_error("unknown test operation");
            }
        } catch (const std::exception& error) {
            result["driver_error"] = error.what();
        }
        replies << Encode(result) << '\n' << std::flush;
    }
    return nodecore_stop() == NODECORE_OK ? 0 : 1;
}
