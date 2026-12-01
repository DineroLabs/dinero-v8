#include <jni.h>

#include "nodecore/nodecore_ffi.h"
#include "nodecore/p2mr_hex.h"
#include "wallet/bip39.h"
#include "wallet/bip32_deriver.h"
#include "wallet/shielded_derivation.h"
#if DINERO_NODECORE_ORCHARD_RUNTIME
#include "orchard_backend.h"
#endif

#include <algorithm>
#include <array>
#include <json/json.h>
#include <openssl/crypto.h>
#include <optional>
#include <sstream>
#include <vector>

namespace {

const char* GetUtf(JNIEnv* env, jstring value) {
    return value == nullptr ? nullptr : env->GetStringUTFChars(value, nullptr);
}

void ReleaseUtf(JNIEnv* env, jstring value, const char* chars) {
    if (value != nullptr && chars != nullptr) {
        env->ReleaseStringUTFChars(value, chars);
    }
}

struct ScopedShieldedAccountKeys {
    dinero::wallet::shielded::ShieldedAccountKeys* keys = nullptr;

    explicit ScopedShieldedAccountKeys(
        dinero::wallet::shielded::ShieldedAccountKeys& input) : keys(&input) {}
    ScopedShieldedAccountKeys(const ScopedShieldedAccountKeys&) = delete;
    ScopedShieldedAccountKeys& operator=(const ScopedShieldedAccountKeys&) = delete;
    ~ScopedShieldedAccountKeys() {
        if (keys != nullptr) OPENSSL_cleanse(keys, sizeof(*keys));
    }
};

} // namespace

namespace {

#if DINERO_NODECORE_ORCHARD_RUNTIME
std::optional<std::vector<uint8_t>> PublicBytes(JNIEnv* env, jbyteArray input,
                                                 size_t maximum, bool allow_empty = false) {
    if (input == nullptr) return std::nullopt;
    const auto length = env->GetArrayLength(input);
    if (length < 0 || (!allow_empty && length == 0) ||
        static_cast<size_t>(length) > maximum) return std::nullopt;
    std::vector<uint8_t> result(static_cast<size_t>(length));
    if (length != 0)
        env->GetByteArrayRegion(input, 0, length, reinterpret_cast<jbyte*>(result.data()));
    if (env->ExceptionCheck()) return std::nullopt;
    return result;
}

jbyteArray PublicResult(JNIEnv* env, const std::vector<uint8_t>& bytes) {
    auto* output = env->NewByteArray(static_cast<jsize>(bytes.size()));
    if (output == nullptr) return nullptr;
    env->SetByteArrayRegion(output, 0, static_cast<jsize>(bytes.size()),
                            reinterpret_cast<const jbyte*>(bytes.data()));
    return env->ExceptionCheck() ? nullptr : output;
}

void AppendLE32(std::vector<uint8_t>& out, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(value >> (8 * i)));
}
void AppendLE64(std::vector<uint8_t>& out, uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>(value >> (8 * i)));
}

std::vector<uint8_t> EncodeFrontier(const dinero::orchard::OrchardFrontier& frontier) {
    std::vector<uint8_t> out;
    out.reserve(44 + frontier.Bytes().size());
    AppendLE64(out, frontier.Size());
    out.insert(out.end(), frontier.Root().begin(), frontier.Root().end());
    AppendLE32(out, static_cast<uint32_t>(frontier.Bytes().size()));
    out.insert(out.end(), frontier.Bytes().begin(), frontier.Bytes().end());
    return out;
}
#endif

} // namespace

// Public Orchard scan material only. The returned facts are *unverified* until
// the phone authenticates the transaction's Merkle branch and full range root.
// Layout: count u32le, then count nullifiers, then count commitments (32 bytes each).
extern "C" JNIEXPORT jbyteArray JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeOrchardFacts(
    JNIEnv* env, jobject, jbyteArray bundle) {
#if DINERO_NODECORE_ORCHARD_RUNTIME
    const auto bytes = PublicBytes(env, bundle, 65'536);
    if (!bytes) return nullptr;
    try {
        const auto parsed = dinero::orchard::ParsedBundle::Decode(*bytes);
        const auto& facts = parsed.UnverifiedFacts();
        if (facts.action_count == 0 || facts.action_count > DINERO_ORCHARD_V1_MAX_ACTIONS)
            return nullptr;
        std::vector<uint8_t> result;
        result.reserve(4 + 64 * facts.action_count);
        AppendLE32(result, facts.action_count);
        for (uint32_t i = 0; i < facts.action_count; ++i)
            result.insert(result.end(), facts.nullifiers[i], facts.nullifiers[i] + 32);
        for (uint32_t i = 0; i < facts.action_count; ++i)
            result.insert(result.end(), facts.commitments[i], facts.commitments[i] + 32);
        return PublicResult(env, result);
    } catch (...) { return nullptr; }
#else
    (void)env; (void)bundle;
    return nullptr;
#endif
}

// Layout: leaf_count u64le, root32, encoded_length u32le, encoded frontier.
extern "C" JNIEXPORT jbyteArray JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeOrchardFrontierEmpty(
    JNIEnv* env, jobject) {
#if DINERO_NODECORE_ORCHARD_RUNTIME
    try { return PublicResult(env, EncodeFrontier(dinero::orchard::OrchardFrontier::Empty())); }
    catch (...) { return nullptr; }
#else
    (void)env;
    return nullptr;
#endif
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeOrchardFrontierAppend(
    JNIEnv* env, jobject, jbyteArray frontier, jbyteArray commitments) {
#if DINERO_NODECORE_ORCHARD_RUNTIME
    const auto encoded = PublicBytes(env, frontier, DINERO_ORCHARD_V1_MAX_FRONTIER_BYTES);
    const auto flat = PublicBytes(env, commitments, 32 * DINERO_ORCHARD_V1_MAX_ACTIONS, true);
    if (!encoded || !flat || flat->size() % 32 != 0) return nullptr;
    try {
        std::vector<dinero::orchard::Hash> values(flat->size() / 32);
        for (size_t i = 0; i < values.size(); ++i)
            std::copy_n(flat->data() + 32 * i, 32, values[i].begin());
        const auto next = dinero::orchard::OrchardFrontier::Decode(*encoded).Append(values);
        return PublicResult(env, EncodeFrontier(next));
    } catch (...) { return nullptr; }
#else
    (void)env; (void)frontier; (void)commitments;
    return nullptr;
#endif
}

namespace {

// m/88'/1448'/0'/{0|1}/index -> nodecore_p2mr_derive_address_json (leaf 0), the
// app's P2MR lane. Throws on any failure; the caller cleanses [seed].
Json::Value DeriveP2mr(const std::vector<uint8_t>& seed, bool is_change, uint32_t index) {
    dinero::BIP32Deriver child(seed.data(), seed.size());
    child.deriveHardened(88);
    child.deriveHardened(1448);
    child.deriveHardened(0);
    child.deriveNormal(is_change ? 1 : 0);
    child.deriveNormal(index);
    auto priv = child.getPrivateKey();
    auto chain = child.getChainCode();
    char* json = nodecore_p2mr_derive_address_json(
        "din", priv.data(), priv.size(), chain.data(), chain.size(), 0);
    OPENSSL_cleanse(priv.data(), priv.size());
    OPENSSL_cleanse(chain.data(), chain.size());
    if (json == nullptr) throw std::runtime_error("P2MR derivation failed");
    Json::Value root;
    Json::CharReaderBuilder builder;
    std::string errors;
    std::istringstream input(json);
    const bool parsed = Json::parseFromStream(builder, input, &root, &errors);
    nodecore_free_string(json);
    if (!parsed || !root["ok"].asBool() || root["address"].asString().empty()) {
        throw std::runtime_error("P2MR derivation failed");
    }
    return root;
}

std::vector<uint8_t> DecodeHex(const std::string& hex) {
    return dinero::nodecore::DecodeP2mrHex(hex);
}

} // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeP2mrAddresses(
    JNIEnv* env, jobject, jstring mnemonic, jstring passphrase,
    jint count, jboolean is_change) {
    const char* mnemonic_chars = GetUtf(env, mnemonic);
    const char* passphrase_chars = GetUtf(env, passphrase);
    if (mnemonic_chars == nullptr || passphrase_chars == nullptr || count < 1 || count > 100) {
        ReleaseUtf(env, passphrase, passphrase_chars);
        ReleaseUtf(env, mnemonic, mnemonic_chars);
        return nullptr;
    }
    std::vector<uint8_t> seed;
    std::ostringstream addresses;
    try {
        if (!dinero::bip39::MnemonicToSeed(mnemonic_chars, passphrase_chars, seed) || seed.size() != 64) {
            throw std::runtime_error("invalid mnemonic");
        }
        for (int index = 0; index < count; ++index) {
            Json::Value root = DeriveP2mr(seed, is_change, static_cast<uint32_t>(index));
            std::string pq_seed = root["pq_seed"].asString();
            OPENSSL_cleanse(pq_seed.data(), pq_seed.size());
            if (index != 0) addresses << '\n';
            addresses << root["address"].asString();
        }
    } catch (...) {
        if (!seed.empty()) OPENSSL_cleanse(seed.data(), seed.size());
        ReleaseUtf(env, passphrase, passphrase_chars);
        ReleaseUtf(env, mnemonic, mnemonic_chars);
        return nullptr;
    }
    OPENSSL_cleanse(seed.data(), seed.size());
    ReleaseUtf(env, passphrase, passphrase_chars);
    ReleaseUtf(env, mnemonic, mnemonic_chars);
    return env->NewStringUTF(addresses.str().c_str());
}

// Signs a P2MR input's 32-byte BIP341 key-path sighash with the key for
// m/88'/1448'/0'/{0|1}/index, after checking that key's script is the coin's.
// Returns the canonical witness item as hex, or null. The key never leaves here.
extern "C" JNIEXPORT jstring JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeP2mrSignWitness(
    JNIEnv* env, jobject, jstring mnemonic, jstring passphrase, jboolean is_change,
    jint index, jstring script_hex, jstring sighash_hex) {
    const char* mnemonic_chars = GetUtf(env, mnemonic);
    const char* passphrase_chars = GetUtf(env, passphrase);
    const char* script_chars = GetUtf(env, script_hex);
    const char* sighash_chars = GetUtf(env, sighash_hex);
    std::vector<uint8_t> seed;
    std::vector<uint8_t> pq_seed;
    jstring result = nullptr;
    try {
        if (mnemonic_chars == nullptr || passphrase_chars == nullptr || script_chars == nullptr ||
            sighash_chars == nullptr || index < 0) throw std::runtime_error("bad arguments");
        if (!dinero::bip39::MnemonicToSeed(mnemonic_chars, passphrase_chars, seed) || seed.size() != 64) {
            throw std::runtime_error("invalid mnemonic");
        }
        Json::Value root = DeriveP2mr(seed, is_change, static_cast<uint32_t>(index));
        std::string pq_hex = root["pq_seed"].asString();
        pq_seed = DecodeHex(pq_hex);
        OPENSSL_cleanse(pq_hex.data(), pq_hex.size());
        if (pq_seed.size() != 32 || root["script_pubkey"].asString() != script_chars) {
            throw std::runtime_error("key does not own this coin");
        }
        const auto sighash = DecodeHex(sighash_chars);
        if (sighash.size() != 32) throw std::runtime_error("bad sighash");
        char* json = nodecore_p2mr_sign_witness_json(pq_seed.data(), pq_seed.size(), sighash.data(), sighash.size());
        if (json == nullptr) throw std::runtime_error("P2MR signing failed");
        Json::Value signed_root;
        Json::CharReaderBuilder builder;
        std::string errors;
        std::istringstream input(json);
        const bool parsed = Json::parseFromStream(builder, input, &signed_root, &errors);
        nodecore_free_string(json);
        if (!parsed || !signed_root["ok"].asBool() || signed_root["witness"].asString().empty()) {
            throw std::runtime_error("P2MR signing failed");
        }
        result = env->NewStringUTF(signed_root["witness"].asString().c_str());
    } catch (...) {
        result = nullptr;
    }
    if (!pq_seed.empty()) OPENSSL_cleanse(pq_seed.data(), pq_seed.size());
    if (!seed.empty()) OPENSSL_cleanse(seed.data(), seed.size());
    ReleaseUtf(env, sighash_hex, sighash_chars);
    ReleaseUtf(env, script_hex, script_chars);
    ReleaseUtf(env, passphrase, passphrase_chars);
    ReleaseUtf(env, mnemonic, mnemonic_chars);
    return result;
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeShieldedAddresses(
    JNIEnv* env, jobject, jstring mnemonic, jstring passphrase, jint count) {
    const char* mnemonic_chars = GetUtf(env, mnemonic);
    const char* passphrase_chars = GetUtf(env, passphrase);
    if (mnemonic_chars == nullptr || passphrase_chars == nullptr || count < 1 || count > 100) {
        ReleaseUtf(env, passphrase, passphrase_chars);
        ReleaseUtf(env, mnemonic, mnemonic_chars);
        return nullptr;
    }
    std::vector<uint8_t> seed;
    std::ostringstream addresses;
    try {
        if (!dinero::bip39::MnemonicToSeed(mnemonic_chars, passphrase_chars, seed) || seed.size() != 64) {
            throw std::runtime_error("invalid mnemonic");
        }
        auto keys = dinero::wallet::shielded::DeriveShieldedAccount(
            seed.data(), seed.size(), 0);
        ScopedShieldedAccountKeys keys_guard(keys);
        for (int index = 0; index < count; ++index) {
            using namespace dinero::wallet::shielded;
            const auto diversifier = ChaCha20Diversifier(keys.dk, static_cast<uint64_t>(index));
            const auto point = HashToPoint(diversifier, kDstDiv);
            const auto pk_d = DerivePkD(keys.ivk, point);
            const auto spend = DeriveDiversifiedSpendPublicKey(keys.ak, diversifier);
            const auto nfk_commitment = NullifierKeyCommitment(
                DeriveDiversifiedNullifierKey(keys.nvk, diversifier));
            const auto payload = BuildAddressPayload(
                diversifier, pk_d, spend, nfk_commitment);
            if (index != 0) addresses << '\n';
            addresses << EncodeShieldedAddress(payload, kHrpMainnet);
        }
    } catch (...) {
        if (!seed.empty()) OPENSSL_cleanse(seed.data(), seed.size());
        ReleaseUtf(env, passphrase, passphrase_chars);
        ReleaseUtf(env, mnemonic, mnemonic_chars);
        return nullptr;
    }
    OPENSSL_cleanse(seed.data(), seed.size());
    ReleaseUtf(env, passphrase, passphrase_chars);
    ReleaseUtf(env, mnemonic, mnemonic_chars);
    return env->NewStringUTF(addresses.str().c_str());
}

extern "C" JNIEXPORT jint JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeStart(
    JNIEnv* env, jobject, jstring datadir, jstring config_json) {
    const char* datadir_chars = GetUtf(env, datadir);
    const char* config_chars = GetUtf(env, config_json);
    if (datadir_chars == nullptr) {
        ReleaseUtf(env, config_json, config_chars);
        return NODECORE_ERROR_INVALID_ARGS;
    }
    const int32_t result = nodecore_start(datadir_chars, config_chars);
    ReleaseUtf(env, config_json, config_chars);
    ReleaseUtf(env, datadir, datadir_chars);
    return result;
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeRpcCall(
    JNIEnv* env, jobject, jstring method, jstring params_json) {
    const char* method_chars = GetUtf(env, method);
    const char* params_chars = GetUtf(env, params_json);
    if (method_chars == nullptr) {
        ReleaseUtf(env, params_json, params_chars);
        return nullptr;
    }
    char* response = nodecore_rpc_call(method_chars, params_chars);
    ReleaseUtf(env, params_json, params_chars);
    ReleaseUtf(env, method, method_chars);
    if (response == nullptr) return nullptr;
    jstring result = env->NewStringUTF(response);
    nodecore_free_string(response);
    return result;
}

extern "C" JNIEXPORT jint JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeStop(JNIEnv*, jobject) {
    return nodecore_stop();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeIsRunning(JNIEnv*, jobject) {
    return nodecore_is_running() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeStatusJson(JNIEnv* env, jobject) {
    char* status = nodecore_get_status_json();
    if (status == nullptr) return nullptr;
    jstring result = env->NewStringUTF(status);
    nodecore_free_string(status);
    return result;
}
