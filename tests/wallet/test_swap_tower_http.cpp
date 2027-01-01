// The public tower's door (tower_http.h): what it answers, and that the buyer's
// side arms only on an answer naming exactly its package. No sockets: the
// buyer's HTTP is wired straight to the tower's handler.
#include "swap_test_tower.h"
#include "wallet/swap/discovered_towers.h"
#include "daemon/node_identity.h"
#include "p2p/service_directory.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>

using namespace dinero::swap;

namespace {

constexpr uint32_t kNow = 1'800'000'000;

// The package of tests/wallet/data (a real, verified regtest package).
std::string GoldenPackage() {
    std::ifstream in(std::string(SWAP_TEST_DATA_DIR) + "/tower_package_golden.txt");
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

using dinero::swap::test::Tower;

}  // namespace

TEST(SwapTowerHttp, TheGoldenPackageIsThere) { ASSERT_GT(GoldenPackage().size(), 1000u); }

TEST(SwapTowerHttp, ABuyerArmsATowerAndSeesItsAckOnlyWhileFresh) {
    Tower tower("swap_tower_http_arm");
    const std::string text = GoldenPackage(), hash = TowerPackageHash(text);
    const auto sink = MakeHttpTowerSink("https://tower.example/", tower.Http());
    const auto ack = MakeHttpTowerAck("https://tower.example", tower.Http());
    EXPECT_FALSE(ack("ignored", hash)) << "nothing sent yet";
    sink(text);
    EXPECT_TRUE(std::filesystem::exists(tower.dir + "/" + hash + ".pkg"));
    EXPECT_FALSE(ack("ignored", hash)) << "held, but the tower has not confirmed it is guarding it";
    MarkTowerArmed(tower.dir, hash, hash, kNow);  // what the tower's loop does while healthy
    tower.now = kNow + 30;
    EXPECT_TRUE(ack("ignored", hash));
    tower.now = kNow + 600;
    EXPECT_FALSE(ack("ignored", hash)) << "the tower stopped confirming";
    sink(text);  // sending it again is harmless
    EXPECT_EQ(tower.posts, 2);
}

TEST(SwapTowerHttp, TheSinkThrowsUnlessTheTowerHoldsExactlyThisPackage) {
    Tower tower("swap_tower_http_refuse");
    const std::string text = GoldenPackage();
    EXPECT_THROW(MakeHttpTowerSink("https://t.example", tower.Http())("not a package"), std::runtime_error);
    tower.limits.max_packages = 0;
    EXPECT_THROW(MakeHttpTowerSink("https://t.example", tower.Http())(text), std::runtime_error) << "full";
    BtcHttp silent;
    silent.post = [](const std::string&, const std::string&) { return BtcHttpResponse{}; };
    EXPECT_THROW(MakeHttpTowerSink("https://t.example", silent)(text), std::runtime_error) << "no answer";
    BtcHttp yes_man;  // says yes without naming the package
    yes_man.post = [](const std::string&, const std::string&) { return BtcHttpResponse{200, "{\"hash\":\"00\"}"}; };
    EXPECT_THROW(MakeHttpTowerSink("https://t.example", yes_man)(text), std::runtime_error);
    // The right hash under a refusal is still a refusal.
    const std::string named = "{\"hash\":\"" + TowerPackageHash(text) + "\"}";
    yes_man.post = [named](const std::string&, const std::string&) { return BtcHttpResponse{503, named}; };
    EXPECT_THROW(MakeHttpTowerSink("https://t.example", yes_man)(text), std::runtime_error);
    yes_man.post = [named](const std::string&, const std::string&) { return BtcHttpResponse{200, named}; };
    EXPECT_NO_THROW(MakeHttpTowerSink("https://t.example", yes_man)(text));
    yes_man.post = [](const std::string&, const std::string&) { return BtcHttpResponse{200, "ok"}; };
    EXPECT_THROW(MakeHttpTowerSink("https://t.example", yes_man)(text), std::runtime_error);
}

TEST(SwapTowerHttp, AnAckIsOnlyAClearYes) {
    const std::string hash(64, 'a');
    auto answers = [&](int status, const std::string& body) {
        BtcHttp h;
        h.get = [=](const std::string&) { return BtcHttpResponse{status, body}; };
        return MakeHttpTowerAck("https://t.example", h)("id", hash);
    };
    EXPECT_TRUE(answers(200, "{\"armed\":true,\"age\":3}"));
    EXPECT_FALSE(answers(200, "{\"armed\":false}"));
    EXPECT_FALSE(answers(200, "{\"armed\":\"true\"}"));
    EXPECT_FALSE(answers(200, "true"));
    EXPECT_FALSE(answers(500, "{\"armed\":true}"));
    EXPECT_FALSE(answers(0, ""));
    int asked = 0;
    BtcHttp h;
    h.get = [&](const std::string&) { ++asked; return BtcHttpResponse{200, "{\"armed\":true}"}; };
    EXPECT_FALSE(MakeHttpTowerAck("https://t.example", h)("id", "../../etc/passwd"));
    EXPECT_EQ(asked, 0) << "only a hash is ever put in an address";
}

TEST(SwapTowerHttp, TheDoorAnswersOnlyWhatItOffers) {
    Tower tower("swap_tower_http_routes");
    auto ask = [&](const char* method, const std::string& target, const std::string& body = "") {
        return HandleTowerHttpRequest(method, target, body, tower.dir, tower.limits, kNow);
    };
    EXPECT_EQ(ask("GET", "/v1/health").status, 200);
    EXPECT_EQ(ask("GET", "/").status, 404);
    EXPECT_EQ(ask("GET", "/v1/packages").status, 405);
    EXPECT_EQ(ask("POST", "/v1/armed/" + std::string(64, 'a')).status, 405);
    EXPECT_EQ(ask("GET", "/v1/armed/" + std::string(64, 'a')).body, "{\"armed\":false}");
    EXPECT_EQ(ask("GET", "/v1/armed/../../x").status, 400);
    EXPECT_EQ(ask("GET", "/v1/armed/" + std::string(64, 'A')).status, 400);
    EXPECT_EQ(ask("POST", "/v1/packages", "junk").status, 400);
    tower.limits.max_package_bytes = 10;
    EXPECT_EQ(ask("POST", "/v1/packages", GoldenPackage()).status, 413);
    EXPECT_TRUE(std::filesystem::is_empty(tower.dir));
    // A store that cannot be written is the tower's problem, not told to strangers.
    const auto gone = HandleTowerHttpRequest("POST", "/v1/packages", GoldenPackage(), tower.dir + "/missing", {}, kNow);
    EXPECT_EQ(gone.status, 500);
    EXPECT_EQ(gone.body.find("missing"), std::string::npos);
}

TEST(SwapTowerHttp, OnlyAnHttpsAddressOrThisMachine) {
    EXPECT_EQ(TowerUrlProblem("https://tower.dinerolabs.org"), "");
    EXPECT_EQ(TowerUrlProblem("https://tower.dinerolabs.org:8443/swap"), "");
    EXPECT_EQ(TowerUrlProblem("http://127.0.0.1:8080"), "");
    EXPECT_EQ(TowerUrlProblem("http://localhost:8080"), "");
    EXPECT_NE(TowerUrlProblem("http://tower.dinerolabs.org"), "");
    EXPECT_NE(TowerUrlProblem("http://127.0.0.1.evil.example"), "");
    EXPECT_NE(TowerUrlProblem("tower.dinerolabs.org"), "");
    EXPECT_NE(TowerUrlProblem("https://"), "");
    EXPECT_NE(TowerUrlProblem("https://user@tower.example"), "");
    EXPECT_NE(TowerUrlProblem("https://tower.example/?x=1"), "");
    EXPECT_NE(TowerUrlProblem("https://tower.example/a b"), "");
}

TEST(SwapTowerHttp, TheTwoTowersReceiveIdenticalPackagesAndEitherCanSurvive) {
    Tower a("swap_tower_http_a"), b("swap_tower_http_b");
    const auto package = GoldenPackage();
    const auto hash = TowerPackageHash(package);
    const std::string pin = "sha256//u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7s=";
    auto both = MakeHttpTowerPair("https://a.example", a.Http(), "https://192.0.2.1", b.Http(), pin);
    EXPECT_TRUE(both.deliver(package, {}).empty());
    EXPECT_EQ(a.posts, 1);
    EXPECT_EQ(b.posts, 1);
    EXPECT_FALSE(both.armed("id", hash));
    MarkTowerArmed(b.dir, hash, hash, kNow);
    EXPECT_TRUE(both.armed("id", hash));
    EXPECT_FALSE(both.armed("id", std::string(64, '0')));
    BtcHttp down;
    down.get = [](const std::string&) { return BtcHttpResponse{}; };
    down.post = [](const std::string&, const std::string&) { return BtcHttpResponse{}; };
    auto only_b = MakeHttpTowerPair("https://a.example", down, "https://192.0.2.1", b.Http(), pin);
    EXPECT_TRUE(IsTowerPackageHash(only_b.deliver(package, {})));
    EXPECT_TRUE(only_b.armed("id", hash));
    b.now += 121;
    EXPECT_FALSE(only_b.armed("id", hash));
    MarkTowerArmed(a.dir, hash, hash, kNow);
    EXPECT_TRUE(both.armed("id", hash));
    auto only_a = MakeHttpTowerPair("https://a.example", a.Http(), "https://192.0.2.1", down, pin);
    EXPECT_TRUE(IsTowerPackageHash(only_a.deliver(package, {})));
    EXPECT_TRUE(only_a.armed("id", hash));
    auto neither = MakeHttpTowerPair("https://a.example", down, "https://192.0.2.1", down, pin);
    EXPECT_THROW(neither.deliver(package, {}), std::runtime_error);
    EXPECT_FALSE(neither.armed("id", hash));
}

TEST(SwapTowerHttp, MissingOrStaleRemoteAgeNeverAuthorizesFunding) {
    for (const auto& body : {R"({"armed":true})", R"({"armed":true,"age":-1})",
                             R"({"armed":true,"age":121})", R"({"armed":true,"age":"1"})"}) {
        BtcHttp h;
        h.get = [body](const std::string&) { return BtcHttpResponse{200, body}; };
        EXPECT_FALSE(MakeHttpTowerAck("https://a.example", h)("id", TowerPackageHash(GoldenPackage())));
    }
}

TEST(SwapTowerHttp, ApprovedMainnetRecipientUsesTheSamePinAcrossRoutes) {
    Tower tower("swap_tower_mainnet_route");
    const auto directory = std::make_shared<dinero::p2p::ServiceDirectory>();
    const std::string node = "706080cc098b9b657d33d29a1776bbae9f4480a6";
    const std::string key = "2496a5f4dd90e883d1c6f4cb731d2a83cf48cd5469818f322a64a441bdebd976";
    std::string last, pin, ip = "127.0.0.1";
    int requests = 0;
    auto factory = [&](const std::string& expected) {
        pin = expected;
        auto http = tower.Http();
        http.post = [&, post = http.post](const std::string& url, const std::string& body) {
            last = url;
            return post(url, body);
        };
        return http;
    };
    auto lookup = [&] { ++requests; return ip; };
    const auto text = GoldenPackage(), hash = TowerPackageHash(text);
    const auto clock = [] { return kNow; };
    for (const auto& entry : {node + ":" + std::string(64, 'a'), std::string(40, 'a') + ":" + key}) {
        auto other = MakeDiscoveredTowers(directory, entry, factory, clock, lookup);
        EXPECT_THROW(other.deliver(text, {}), std::runtime_error);
    }
    EXPECT_EQ(requests, 0);
    auto client = MakeDiscoveredTowers(directory, node + ":" + key, factory, clock, lookup);
    EXPECT_EQ(pin, "sha256//JJal9N2Q6IPRxvTLcx0qg89IzVRpgY8yKmSkQb3r2XY=");
    EXPECT_THROW(client.deliver(text, {}), std::runtime_error);
    EXPECT_EQ(tower.posts, 0);
    ip = "8.8.4.4";
    EXPECT_TRUE(client.deliver(text, {}).empty());
    EXPECT_EQ(last, "https://8.8.4.4:443/v1/packages");
    EXPECT_FALSE(client.armed("id", hash));
    MarkTowerArmed(tower.dir, hash, hash, kNow);
    EXPECT_TRUE(client.armed("id", hash));
    ip.clear();
    EXPECT_FALSE(client.armed("id", hash));
    auto disabled = MakeDiscoveredTowers(directory, node + ":" + key, factory, clock);
    EXPECT_THROW(disabled.deliver(text, {}), std::runtime_error);
}

TEST(SwapTowerHttp, DiscoveryPinsBothServicesAndRechecksBeforeEachRequest) {
    using namespace dinero::p2p;
    Tower first("swap_tower_discovery_a"), second("swap_tower_discovery_b");
    dinero::daemon::NodeIdentity a, b;
    ASSERT_TRUE(a.initialize(first.dir));
    ASSERT_TRUE(b.initialize(second.dir));
    const auto directory = std::make_shared<ServiceDirectory>();
    const ServiceSpec one{ServiceKind::Tower, 443, 0, std::string(64, 'a')};
    const ServiceSpec two{ServiceKind::Tower, 8443, 0, std::string(64, 'b')};
    const auto primary = a.get_node_id() + ":" + one.key;
    const auto backup = b.get_node_id() + ":" + two.key;
    uint32_t now = kNow;
    std::string last;
    auto factory = [&](const std::string& pin) {
        if (pin == "sha256//qqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqo=") return first.Http();
        EXPECT_EQ(pin, "sha256//u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7s=");
        auto http = second.Http();
        http.post = [&, send = http.post](const std::string& url, const std::string& body) {
            last = url;
            return send(url, body);
        };
        return http;
    };
    for (const auto& bad : {primary + ",", primary + "," + primary, backup + "," + backup + "," + primary,
                            primary + "," + b.get_node_id() + ":" + one.key, std::string("https://host")}) {
        EXPECT_THROW(MakeDiscoveredTowers(directory, bad, factory), std::invalid_argument);
    }
    auto towers = MakeDiscoveredTowers(directory, primary + "," + backup, factory, [&] { return now; });
    const auto text = GoldenPackage(), hash = TowerPackageHash(text);
    EXPECT_THROW(towers.deliver(text, {}), std::runtime_error);
    // Same service key under a different identity, or a different key for a known node.
    ASSERT_TRUE(directory->Accept(SignService(a, 5, two, "8.8.8.1", now), 5, now));
    EXPECT_THROW(towers.deliver(text, {}), std::runtime_error);
    EXPECT_EQ(first.posts + second.posts, 0);
    ++now;
    ASSERT_TRUE(directory->Accept(SignService(a, 5, one, "8.8.8.1", now), 5, now));
    ASSERT_TRUE(directory->Accept(SignService(b, 5, two, "8.8.8.2", now), 5, now));
    EXPECT_TRUE(towers.deliver(text, {}).empty());
    EXPECT_EQ(first.posts, 1);
    EXPECT_EQ(second.posts, 1);
    EXPECT_EQ(last, "https://8.8.8.2:8443/v1/packages");
    EXPECT_FALSE(towers.armed("id", hash));
    MarkTowerArmed(second.dir, hash, hash, kNow);
    EXPECT_TRUE(towers.armed("id", hash));
    EXPECT_FALSE(towers.armed("id", std::string(64, 'a')));
    MarkTowerArmed(first.dir, hash, hash, kNow);
    first.offline = true;
    EXPECT_TRUE(towers.armed("id", hash));
    second.offline = true;
    EXPECT_FALSE(towers.armed("id", hash));
    first.offline = false;
    EXPECT_TRUE(towers.armed("id", hash));
    second.offline = false;
    now += kServiceTTL;
    EXPECT_FALSE(towers.armed("id", hash));
    EXPECT_THROW(towers.deliver(text, {}), std::runtime_error);
    ASSERT_TRUE(directory->Accept(SignService(b, 5, two, "2606:4700::1", now), 5, now));
    const auto pending = towers.deliver(text, {});
    ASSERT_TRUE(IsTowerPackageHash(pending));
    EXPECT_EQ(last, "https://[2606:4700::1]:8443/v1/packages");
    EXPECT_EQ(first.posts, 1);
    EXPECT_EQ(second.posts, 2);
    // A changed operator, changed SPKI or switching back to a single sink
    // must never redirect a previously queued package.
    const auto changed = a.get_node_id() + ":" + two.key;
    ASSERT_TRUE(directory->Accept(SignService(a, 5, two, "8.8.8.3", now), 5, now));
    auto rekeyed = MakeDiscoveredTowers(directory, changed, factory, [&] { return now; });
    EXPECT_THROW(rekeyed.deliver(text, pending), std::runtime_error);
    EXPECT_THROW(towers.deliver(text, pending), std::runtime_error);
    auto single = SingleDelivery(MakeHttpTowerSink("https://legacy.example", first.Http()));
    EXPECT_THROW(single(text, pending), std::runtime_error);
    EXPECT_THROW(towers.deliver(text, std::string(64, '1')), std::runtime_error);
    EXPECT_EQ(first.posts, 1);
    EXPECT_EQ(second.posts, 2);
    ++now;
    ASSERT_TRUE(directory->Accept(SignService(a, 5, one, "8.8.8.4", now), 5, now));
    EXPECT_TRUE(towers.deliver(text, pending).empty());
    EXPECT_EQ(first.posts, 2);
    EXPECT_EQ(second.posts, 2);
}
