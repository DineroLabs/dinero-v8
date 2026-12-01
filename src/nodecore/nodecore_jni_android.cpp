#include <jni.h>

#include "nodecore/nodecore_ffi.h"
#include "nodecore/p2mr_hex.h"
#include "wallet/bip39.h"
#include "wallet/bip32_deriver.h"
#include "wallet/shielded_derivation.h"

#if DINERO_NODECORE_ORCHARD_RUNTIME
#include "orchard_backend_ffi.h"
#endif

#include <json/json.h>
#include <openssl/crypto.h>
#include <algorithm>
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

#if DINERO_NODECORE_ORCHARD_RUNTIME
void Write32LE(uint8_t* output, uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) output[shift / 8] = uint8_t(value >> shift);
}

void Write64LE(uint8_t* output, uint64_t value) {
    for (unsigned shift = 0; shift < 64; shift += 8) output[shift / 8] = uint8_t(value >> shift);
}

jbyteArray ReturnBytes(JNIEnv* env, const std::vector<uint8_t>& bytes) {
    auto* result = env->NewByteArray(static_cast<jsize>(bytes.size()));
    if (result != nullptr && !bytes.empty()) {
        env->SetByteArrayRegion(result, 0, static_cast<jsize>(bytes.size()),
                                reinterpret_cast<const jbyte*>(bytes.data()));
    }
    return result;
}

jbyteArray ReturnFrontier(JNIEnv* env, const DineroOrchardFrontier& frontier) {
    if (frontier.encoded_length < 16 ||
        frontier.encoded_length > DINERO_ORCHARD_V1_MAX_FRONTIER_BYTES ||
        frontier.leaf_count > (uint64_t{1} << 32)) return nullptr;
    std::vector<uint8_t> bytes(44 + frontier.encoded_length);
    Write64LE(bytes.data(), frontier.leaf_count);
    std::copy(frontier.root, frontier.root + 32, bytes.begin() + 8);
    Write32LE(bytes.data() + 40, frontier.encoded_length);
    std::copy(frontier.encoded, frontier.encoded + frontier.encoded_length,
              bytes.begin() + 44);
    return ReturnBytes(env, bytes);
}
#endif

} // namespace

// Light v2 uses these only after its own header, Merkle and state-point checks.
// No wallet secret enters the public bundle/facts or frontier JNI methods.
extern "C" JNIEXPORT jbyteArray JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeOrchardFacts(
    JNIEnv* env, jobject, jbyteArray bundle) {
#if DINERO_NODECORE_ORCHARD_RUNTIME
    if (bundle == nullptr) return nullptr;
    const jsize length = env->GetArrayLength(bundle);
    if (length <= 0 || length > 65'536) return nullptr;
    std::vector<uint8_t> input(static_cast<size_t>(length));
    env->GetByteArrayRegion(bundle, 0, length, reinterpret_cast<jbyte*>(input.data()));
    if (env->ExceptionCheck()) return nullptr;
    DineroOrchardHandle* handle = nullptr;
    if (dinero_orchard_decode_v1(input.data(), input.size(), &handle) != DINERO_ORCHARD_OK ||
        handle == nullptr) return nullptr;
    DineroOrchardFacts facts{};
    const int32_t facts_status = dinero_orchard_facts_v1(handle, &facts);
    const int32_t free_status = dinero_orchard_free_v1(handle);
    if (facts_status != DINERO_ORCHARD_OK || free_status != DINERO_ORCHARD_OK ||
        facts.action_count == 0 || facts.action_count > DINERO_ORCHARD_V1_MAX_ACTIONS)
        return nullptr;
    const size_t count = facts.action_count;
    std::vector<uint8_t> output(4 + count * 64);
    Write32LE(output.data(), facts.action_count);
    for (size_t i = 0; i < count; ++i) {
        std::copy(facts.nullifiers[i], facts.nullifiers[i] + 32,
                  output.begin() + 4 + i * 32);
        std::copy(facts.commitments[i], facts.commitments[i] + 32,
                  output.begin() + 4 + count * 32 + i * 32);
    }
    return ReturnBytes(env, output);
#else
    (void)env;
    (void)bundle;
    return nullptr;
#endif
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeOrchardFrontierEmpty(
    JNIEnv* env, jobject) {
#if DINERO_NODECORE_ORCHARD_RUNTIME
    DineroOrchardFrontier frontier{};
    if (dinero_orchard_frontier_empty_v1(&frontier) != DINERO_ORCHARD_OK) return nullptr;
    return ReturnFrontier(env, frontier);
#else
    (void)env;
    return nullptr;
#endif
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeOrchardFrontierAppend(
    JNIEnv* env, jobject, jbyteArray encoded, jbyteArray commitments) {
#if DINERO_NODECORE_ORCHARD_RUNTIME
    if (encoded == nullptr || commitments == nullptr) return nullptr;
    const jsize encoded_size = env->GetArrayLength(encoded);
    const jsize commitments_size = env->GetArrayLength(commitments);
    if (encoded_size < 16 || encoded_size > DINERO_ORCHARD_V1_MAX_FRONTIER_BYTES ||
        commitments_size < 0 || commitments_size > DINERO_ORCHARD_V1_MAX_ACTIONS * 32 ||
        commitments_size % 32 != 0) return nullptr;
    std::vector<uint8_t> encoded_bytes(static_cast<size_t>(encoded_size));
    std::vector<uint8_t> leaves(static_cast<size_t>(commitments_size));
    env->GetByteArrayRegion(encoded, 0, encoded_size,
                            reinterpret_cast<jbyte*>(encoded_bytes.data()));
    if (commitments_size != 0) {
        env->GetByteArrayRegion(commitments, 0, commitments_size,
                                reinterpret_cast<jbyte*>(leaves.data()));
    }
    if (env->ExceptionCheck()) return nullptr;
    DineroOrchardFrontier next{};
    if (dinero_orchard_frontier_append_v1(encoded_bytes.data(), encoded_bytes.size(),
            leaves.empty() ? nullptr : leaves.data(), leaves.size() / 32, &next) !=
        DINERO_ORCHARD_OK) return nullptr;
    return ReturnFrontier(env, next);
#else
    (void)env;
    (void)encoded;
    (void)commitments;
    return nullptr;
#endif
}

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
