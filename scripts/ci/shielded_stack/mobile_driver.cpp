// Private to the qualification executable; JSON replies have a separate fd
// because the linked daemon and its dependencies also write to stdout.
#include "nodecore/nodecore_ffi.h"
#include "orchard_backend_ffi.h"
#include <json/json.h>
#include <array>
#include <cstdio>
#include <iostream>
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

int main() {
    FILE* replies = fdopen(dup(STDOUT_FILENO), "w");
    if (!replies || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) return 1;
    Json::StreamWriterBuilder json;
    json["indentation"] = "";
    std::string line;
    while (std::getline(std::cin, line)) {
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
        if (stop) return value.isInt() && value.asInt() == 0 ? 0 : 1;
    }
    return 1;
}
