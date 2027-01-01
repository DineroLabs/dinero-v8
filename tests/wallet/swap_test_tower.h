// Copyright (c) 2026 The Dinero Developers. Distributed under the MIT license.
#pragma once

#include "wallet/swap/tower_http.h"

#include <filesystem>
#include <random>
#include <stdexcept>

namespace dinero::swap::test {
// A real, isolated inbox and HTTP handler. Drop transport at this boundary
// without changing wallet selection, package validation or arming logic.
struct Tower {
    std::string dir;
    TowerIntakeLimits limits;
    uint32_t now{1'800'000'000};
    bool offline{false};
    int posts{0}, gets{0};
    explicit Tower(const char* name) {
        const auto path = std::filesystem::temp_directory_path() / (std::string(name) + "_" +
            std::to_string(std::random_device{}()));
        if (!std::filesystem::create_directory(path)) throw std::runtime_error("cannot create test inbox");
        dir = path.string();
    }
    Tower(const Tower&) = delete;
    Tower& operator=(const Tower&) = delete;
    ~Tower() { std::filesystem::remove_all(dir); }
    static std::string PathOf(const std::string& url) {
        const auto at = url.find('/', std::string("https://").size());
        return at == std::string::npos ? "/" : url.substr(at);
    }
    BtcHttp Http() {
        BtcHttp h;
        h.get = [this](const std::string& url) {
            ++gets;
            if (offline) return BtcHttpResponse{};
            const auto r = HandleTowerHttpRequest("GET", PathOf(url), "", dir, limits, now);
            return BtcHttpResponse{r.status, r.body};
        };
        h.post = [this](const std::string& url, const std::string& body) {
            ++posts;
            if (offline) throw std::runtime_error("tower offline");
            const auto r = HandleTowerHttpRequest("POST", PathOf(url), body, dir, limits, now);
            return BtcHttpResponse{r.status, r.body};
        };
        return h;
    }
};
}  // namespace dinero::swap::test
