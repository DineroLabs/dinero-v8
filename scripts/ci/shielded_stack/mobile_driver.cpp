// The qualification driver keeps protocol replies separate from native daemon logs.
#include "nodecore/nodecore_ffi.h"
#include "orchard_backend_ffi.h"
#include <json/json.h>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#ifdef __ANDROID__
#include <jni.h>
#endif
#include <sstream>
#include <stdexcept>
#include <unistd.h>

static Json::Value parse(const std::string& text) {
    Json::Value value;
    std::string error;
    Json::CharReaderBuilder parser;
    std::istringstream input(text);
    if (!Json::parseFromStream(parser, input, &value, &error)) throw std::runtime_error("invalid JSON");
    return value;
}

static Json::Value addresses(const std::string& viewing) {
    std::array<uint8_t, 96> fvk{};
    if (dinero_orchard_viewing_key_decode_v1(reinterpret_cast<const uint8_t*>(viewing.data()),
            viewing.size(), 2, fvk.data()) != 0) throw std::runtime_error("invalid regtest viewing key");
    Json::Value result(Json::arrayValue);
    for (uint8_t scope : {0, 1}) {
        std::array<uint8_t, 11> index{};
        std::array<uint8_t, 43> raw{};
        DineroOrchardAddressText text{};
        if (dinero_orchard_wallet_receiver_v1(fvk.data(), scope, index.data(), raw.data()) != 0 ||
            dinero_orchard_address_encode_v1(raw.data(), 2, &text) != 0) throw std::runtime_error("receiver");
        result.append(std::string(reinterpret_cast<const char*>(text.text), text.length));
    }
    return result;
}

static int serve(FILE* input, FILE* replies) {
    Json::StreamWriterBuilder json;
    json["indentation"] = "";
    char* line = nullptr;
    size_t capacity = 0;
    int status = 1;
    while (::getline(&line, &capacity, input) >= 0) {
        Json::Value value;
        bool stop = false;
        try {
            auto request = parse(line);
            auto op = request["op"].asString();
            if (op == "start") {
                if (request["config"]["network"] != "regtest") throw std::runtime_error("regtest required");
                value = nodecore_start(request["datadir"].asCString(), Json::writeString(json,request["config"]).c_str());
            } else if (op == "rpc") {
                char* data = nodecore_rpc_call(request["method"].asCString(), Json::writeString(json,request["params"]).c_str());
                if (!data) throw std::runtime_error("RPC returned no response");
                const std::string owned(data);
                nodecore_free_string(data);
                value = parse(owned);
            } else if (op == "addresses") {
                value = addresses(request["viewing_key"].asString());
            } else if (op == "stop") {
                value = nodecore_stop();
                stop = true;
            } else throw std::runtime_error("unknown fixture request");
        } catch (const std::exception& e) {
            value["driver_error"] = e.what();
        }
        std::fprintf(replies, "DINERO_REPLY %s\n", Json::writeString(json, value).c_str());
        std::fflush(replies);
        if (stop) {
            status = value.isInt() && value.asInt() == 0 ? 0 : 1;
            break;
        }
    }
    std::free(line);
    return status;
}

#ifdef __ANDROID__
// The instrumentation process owns the socket and log descriptors throughout this call.
extern "C" JNIEXPORT jint JNICALL
Java_org_dinerolabs_qualification_DriverInstrumentation_runDriver(JNIEnv*, jclass, jint socket, jint log) {
    using File = std::unique_ptr<FILE, decltype(&std::fclose)>;
    File input(fdopen(dup(socket), "r"), std::fclose);
    File replies(fdopen(dup(socket), "w"), std::fclose);
    if (!input || !replies) return 1;
    // Daemon libraries write to both standard streams. Keep their diagnostics in
    // private app storage and restore the instrumentation process streams on exit.
    int saved_out = dup(STDOUT_FILENO), saved_err = dup(STDERR_FILENO);
    int result = 1;
    if (saved_out >= 0 && saved_err >= 0 &&
        dup2(log, STDOUT_FILENO) >= 0 && dup2(log, STDERR_FILENO) >= 0) {
        result = serve(input.get(), replies.get());
        std::fflush(stdout);
        std::fflush(stderr);
    }
    if (saved_out >= 0) { dup2(saved_out, STDOUT_FILENO); close(saved_out); }
    if (saved_err >= 0) { dup2(saved_err, STDERR_FILENO); close(saved_err); }
    return result;
}
#else
int main() {
    FILE* replies = fdopen(dup(STDOUT_FILENO), "w");
    if (!replies || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) return 1;
    const int status = serve(stdin, replies);
    std::fclose(replies);
    return status;
}
#endif
