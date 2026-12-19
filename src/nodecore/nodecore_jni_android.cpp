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
#include <array>
#include <memory>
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

jbyteArray ReturnBytes(JNIEnv* env, const uint8_t* bytes, size_t size) {
    auto* result = env->NewByteArray(static_cast<jsize>(size));
    if (result != nullptr && size != 0) {
        env->SetByteArrayRegion(result, 0, static_cast<jsize>(size),
                                reinterpret_cast<const jbyte*>(bytes));
    }
    return result;
}

jbyteArray ReturnBytes(JNIEnv* env, const std::vector<uint8_t>& bytes) {
    return ReturnBytes(env, bytes.data(), bytes.size());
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

jbyteArray ReturnWitness(JNIEnv* env, const DineroOrchardWitness* witness) {
    DineroOrchardStoredWitness stored{};
    const auto status = dinero_orchard_witness_encode_v1(witness, &stored);
    if (status != DINERO_ORCHARD_OK || stored.length == 0 ||
        stored.length > DINERO_ORCHARD_V1_MAX_WITNESS_BYTES) {
        OPENSSL_cleanse(&stored, sizeof(stored));
        return nullptr;
    }
    jbyteArray result = ReturnBytes(env, stored.bytes, stored.length);
    OPENSSL_cleanse(&stored, sizeof(stored));
    return result;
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

// Wallet-private Light v2 helpers. The app supplies the unlocked wallet's
// mnemonic and keeps the returned full viewing key only during its scan.
// The viewing key reveals payment history but cannot authorize a spend.
extern "C" JNIEXPORT jbyteArray JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeOrchardViewingKey(
    JNIEnv* env, jobject, jstring mnemonic, jstring passphrase, jint account_index) {
#if DINERO_NODECORE_ORCHARD_RUNTIME
    if (mnemonic == nullptr || passphrase == nullptr || account_index < 0) return nullptr;
    const char* mnemonic_chars = GetUtf(env, mnemonic);
    const char* passphrase_chars = GetUtf(env, passphrase);
    if (mnemonic_chars == nullptr || passphrase_chars == nullptr) {
        ReleaseUtf(env, passphrase, passphrase_chars);
        ReleaseUtf(env, mnemonic, mnemonic_chars);
        return nullptr;
    }
    std::vector<uint8_t> seed;
    std::array<uint8_t, 96> viewing_key{};
    bool valid = false;
    try {
        if (dinero::bip39::MnemonicToSeed(mnemonic_chars, passphrase_chars, seed) &&
            seed.size() == 64) {
            DineroOrchardWalletKeys* keys = nullptr;
            const auto key_status = dinero_orchard_wallet_keys_v1(
                seed.data(), seed.size(), static_cast<uint32_t>(account_index), &keys);
            if (key_status == DINERO_ORCHARD_OK && keys != nullptr) {
                const auto view_status = dinero_orchard_wallet_fvk_v1(keys, viewing_key.data());
                const auto free_status = dinero_orchard_wallet_free_v1(keys);
                valid = view_status == DINERO_ORCHARD_OK && free_status == DINERO_ORCHARD_OK;
            } else if (keys != nullptr) {
                (void)dinero_orchard_wallet_free_v1(keys);
            }
        }
    } catch (...) {
        valid = false;
    }
    if (!seed.empty()) OPENSSL_cleanse(seed.data(), seed.size());
    ReleaseUtf(env, passphrase, passphrase_chars);
    ReleaseUtf(env, mnemonic, mnemonic_chars);
    jbyteArray result = nullptr;
    if (valid) result = ReturnBytes(env, viewing_key.data(), viewing_key.size());
    OPENSSL_cleanse(viewing_key.data(), viewing_key.size());
    return result;
#else
    (void)env; (void)mnemonic; (void)passphrase; (void)account_index;
    return nullptr;
#endif
}

// Derive a public Orchard receive address from the selected account's FVK.
// Diversifier indices are bounded to the app's 32-bit address counter.
extern "C" JNIEXPORT jstring JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeOrchardReceiveAddress(
    JNIEnv* env, jobject, jbyteArray viewing_key, jint scope, jlong index) {
#if DINERO_NODECORE_ORCHARD_RUNTIME
    if (viewing_key == nullptr || env->GetArrayLength(viewing_key) != 96 ||
        scope < 0 || scope > 1 || index < 0 || index > UINT32_MAX) return nullptr;
    std::array<uint8_t, 96> fvk{};
    env->GetByteArrayRegion(viewing_key, 0, 96, reinterpret_cast<jbyte*>(fvk.data()));
    if (env->ExceptionCheck()) {
        OPENSSL_cleanse(fvk.data(), fvk.size());
        return nullptr;
    }
    std::array<uint8_t, 11> diversifier{};
    Write32LE(diversifier.data(), static_cast<uint32_t>(index));
    std::array<uint8_t, 43> receiver{};
    const auto receiver_status = dinero_orchard_wallet_receiver_v1(
        fvk.data(), static_cast<uint8_t>(scope), diversifier.data(), receiver.data());
    OPENSSL_cleanse(fvk.data(), fvk.size());
    if (receiver_status != DINERO_ORCHARD_OK) return nullptr;
    DineroOrchardAddressText address{};
    if (dinero_orchard_address_encode_v1(receiver.data(), 0, &address) != DINERO_ORCHARD_OK ||
        address.length == 0 || address.length > sizeof(address.text)) return nullptr;
    std::string text(reinterpret_cast<const char*>(address.text), address.length);
    return env->NewStringUTF(text.c_str());
#else
    (void)env; (void)viewing_key; (void)scope; (void)index;
    return nullptr;
#endif
}

// Result: 0 for an unowned action; 1 + amount(LE8) + cmx(32) + nullifier(32)
// + recipient(43) + memo(512) for an owned action. Null means native failure.
extern "C" JNIEXPORT jbyteArray JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeOrchardReceiveNote(
    JNIEnv* env, jobject, jbyteArray bundle, jbyteArray viewing_key,
    jint scope, jint action_index) {
#if DINERO_NODECORE_ORCHARD_RUNTIME
    if (bundle == nullptr || viewing_key == nullptr || scope < 0 || scope > 1 ||
        action_index < 0 || static_cast<uint32_t>(action_index) >= DINERO_ORCHARD_V1_MAX_ACTIONS)
        return nullptr;
    const jsize bundle_size = env->GetArrayLength(bundle);
    if (bundle_size <= 0 || bundle_size > 65'536 || env->GetArrayLength(viewing_key) != 96)
        return nullptr;
    std::vector<uint8_t> encoded(static_cast<size_t>(bundle_size));
    std::array<uint8_t, 96> fvk{};
    env->GetByteArrayRegion(bundle, 0, bundle_size, reinterpret_cast<jbyte*>(encoded.data()));
    env->GetByteArrayRegion(viewing_key, 0, 96, reinterpret_cast<jbyte*>(fvk.data()));
    if (env->ExceptionCheck()) {
        OPENSSL_cleanse(fvk.data(), fvk.size());
        return nullptr;
    }
    DineroOrchardHandle* raw = nullptr;
    if (dinero_orchard_decode_v1(encoded.data(), encoded.size(), &raw) != DINERO_ORCHARD_OK ||
        raw == nullptr) {
        OPENSSL_cleanse(fvk.data(), fvk.size());
        return nullptr;
    }
    std::unique_ptr<DineroOrchardHandle, decltype(&dinero_orchard_free_v1)> handle(
        raw, dinero_orchard_free_v1);
    DineroOrchardNote* received = nullptr;
    const auto receive_status = dinero_orchard_receive_note_v1(
        handle.get(), fvk.data(), static_cast<uint8_t>(scope),
        static_cast<uint32_t>(action_index), &received);
    OPENSSL_cleanse(fvk.data(), fvk.size());
    if (receive_status != DINERO_ORCHARD_OK) {
        if (received != nullptr) (void)dinero_orchard_note_free_v1(received);
        return nullptr;
    }
    if (received == nullptr) return ReturnBytes(env, {0});
    std::unique_ptr<DineroOrchardNote, decltype(&dinero_orchard_note_free_v1)> note(
        received, dinero_orchard_note_free_v1);
    DineroOrchardNoteFacts facts{};
    if (dinero_orchard_note_facts_v1(note.get(), &facts) != DINERO_ORCHARD_OK) {
        OPENSSL_cleanse(&facts, sizeof(facts));
        return nullptr;
    }
    std::array<uint8_t, 1 + 8 + 32 + 32 + 43 + 512> output{};
    output[0] = 1;
    Write64LE(output.data() + 1, facts.amount);
    std::copy(facts.commitment, facts.commitment + 32, output.begin() + 9);
    std::copy(facts.nullifier, facts.nullifier + 32, output.begin() + 41);
    std::copy(facts.recipient, facts.recipient + 43, output.begin() + 73);
    std::copy(facts.memo, facts.memo + 512, output.begin() + 116);
    jbyteArray result = ReturnBytes(env, output.data(), output.size());
    OPENSSL_cleanse(&facts, sizeof(facts));
    OPENSSL_cleanse(output.data(), output.size());
    return result;
#else
    (void)env; (void)bundle; (void)viewing_key; (void)scope; (void)action_index;
    return nullptr;
#endif
}

// The wallet scanner creates a path from an authenticated public frontier and
// action list. The Java side checks each output against the verified statepoint.
extern "C" JNIEXPORT jbyteArray JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeOrchardWitnessCreate(
    JNIEnv* env, jobject, jbyteArray parent, jbyteArray commitments, jint action_index) {
#if DINERO_NODECORE_ORCHARD_RUNTIME
    if (parent == nullptr || commitments == nullptr || action_index < 0) return nullptr;
    const jsize parent_size = env->GetArrayLength(parent);
    const jsize leaves_size = env->GetArrayLength(commitments);
    if (parent_size < 16 || parent_size > DINERO_ORCHARD_V1_MAX_FRONTIER_BYTES ||
        leaves_size <= 0 || leaves_size > DINERO_ORCHARD_V1_MAX_ACTIONS * 32 ||
        leaves_size % 32 != 0 || action_index >= leaves_size / 32) return nullptr;
    std::vector<uint8_t> parent_bytes(static_cast<size_t>(parent_size));
    std::vector<uint8_t> leaves(static_cast<size_t>(leaves_size));
    env->GetByteArrayRegion(parent, 0, parent_size,
                            reinterpret_cast<jbyte*>(parent_bytes.data()));
    env->GetByteArrayRegion(commitments, 0, leaves_size,
                            reinterpret_cast<jbyte*>(leaves.data()));
    if (env->ExceptionCheck()) return nullptr;
    DineroOrchardWitness* raw = nullptr;
    if (dinero_orchard_witness_create_v1(parent_bytes.data(), parent_bytes.size(),
            leaves.data(), leaves.size() / 32, static_cast<size_t>(action_index), &raw) !=
            DINERO_ORCHARD_OK || raw == nullptr) {
        if (raw != nullptr) (void)dinero_orchard_witness_free_v1(raw);
        return nullptr;
    }
    std::unique_ptr<DineroOrchardWitness, decltype(&dinero_orchard_witness_free_v1)> witness(
        raw, dinero_orchard_witness_free_v1);
    return ReturnWitness(env, witness.get());
#else
    (void)env; (void)parent; (void)commitments; (void)action_index;
    return nullptr;
#endif
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeOrchardWitnessAdvance(
    JNIEnv* env, jobject, jbyteArray encoded, jbyteArray commitment,
    jbyteArray parent_root, jlong parent_leaf_count,
    jbyteArray commitments, jbyteArray next_root) {
#if DINERO_NODECORE_ORCHARD_RUNTIME
    if (encoded == nullptr || commitment == nullptr || parent_root == nullptr ||
        commitments == nullptr || next_root == nullptr || parent_leaf_count < 0 ||
        static_cast<uint64_t>(parent_leaf_count) > (uint64_t{1} << 32)) return nullptr;
    const jsize encoded_size = env->GetArrayLength(encoded);
    const jsize leaves_size = env->GetArrayLength(commitments);
    if (encoded_size <= 0 || encoded_size > DINERO_ORCHARD_V1_MAX_WITNESS_BYTES ||
        env->GetArrayLength(commitment) != 32 || env->GetArrayLength(parent_root) != 32 ||
        env->GetArrayLength(next_root) != 32 || leaves_size < 0 ||
        leaves_size > DINERO_ORCHARD_V1_MAX_ACTIONS * 32 || leaves_size % 32 != 0)
        return nullptr;
    std::vector<uint8_t> bytes(static_cast<size_t>(encoded_size));
    std::vector<uint8_t> leaves(static_cast<size_t>(leaves_size));
    std::array<uint8_t, 32> cmx{}, parent_hash{}, next_hash{};
    env->GetByteArrayRegion(encoded, 0, encoded_size, reinterpret_cast<jbyte*>(bytes.data()));
    env->GetByteArrayRegion(commitment, 0, 32, reinterpret_cast<jbyte*>(cmx.data()));
    env->GetByteArrayRegion(parent_root, 0, 32,
                            reinterpret_cast<jbyte*>(parent_hash.data()));
    env->GetByteArrayRegion(next_root, 0, 32,
                            reinterpret_cast<jbyte*>(next_hash.data()));
    if (leaves_size != 0) env->GetByteArrayRegion(commitments, 0, leaves_size,
                                                  reinterpret_cast<jbyte*>(leaves.data()));
    if (env->ExceptionCheck()) return nullptr;
    DineroOrchardWitness* old_raw = nullptr;
    if (dinero_orchard_witness_decode_v1(bytes.data(), bytes.size(), cmx.data(),
            parent_hash.data(), static_cast<uint64_t>(parent_leaf_count), &old_raw) !=
            DINERO_ORCHARD_OK || old_raw == nullptr) {
        if (old_raw != nullptr) (void)dinero_orchard_witness_free_v1(old_raw);
        return nullptr;
    }
    std::unique_ptr<DineroOrchardWitness, decltype(&dinero_orchard_witness_free_v1)> old(
        old_raw, dinero_orchard_witness_free_v1);
    DineroOrchardWitness* next_raw = nullptr;
    if (dinero_orchard_witness_append_v1(old.get(),
            leaves.empty() ? nullptr : leaves.data(), leaves.size() / 32,
            parent_hash.data(), next_hash.data(), &next_raw) != DINERO_ORCHARD_OK ||
        next_raw == nullptr) {
        if (next_raw != nullptr) (void)dinero_orchard_witness_free_v1(next_raw);
        return nullptr;
    }
    std::unique_ptr<DineroOrchardWitness, decltype(&dinero_orchard_witness_free_v1)> next(
        next_raw, dinero_orchard_witness_free_v1);
    return ReturnWitness(env, next.get());
#else
    (void)env; (void)encoded; (void)commitment; (void)parent_root;
    (void)parent_leaf_count; (void)commitments; (void)next_root;
    return nullptr;
#endif
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_dinerolabs_dinerodpi_node_NativeNodeCore_nativeOrchardWitnessCheck(
    JNIEnv* env, jobject, jbyteArray encoded, jbyteArray commitment,
    jbyteArray root, jlong leaf_count, jlong position) {
#if DINERO_NODECORE_ORCHARD_RUNTIME
    if (encoded == nullptr || commitment == nullptr || root == nullptr ||
        leaf_count < 0 || static_cast<uint64_t>(leaf_count) > (uint64_t{1} << 32) ||
        position < 0 || position > UINT32_MAX) return JNI_FALSE;
    const jsize encoded_size = env->GetArrayLength(encoded);
    if (encoded_size <= 0 || encoded_size > DINERO_ORCHARD_V1_MAX_WITNESS_BYTES ||
        env->GetArrayLength(commitment) != 32 || env->GetArrayLength(root) != 32)
        return JNI_FALSE;
    std::vector<uint8_t> bytes(static_cast<size_t>(encoded_size));
    std::array<uint8_t, 32> cmx{}, root_hash{};
    env->GetByteArrayRegion(encoded, 0, encoded_size, reinterpret_cast<jbyte*>(bytes.data()));
    env->GetByteArrayRegion(commitment, 0, 32, reinterpret_cast<jbyte*>(cmx.data()));
    env->GetByteArrayRegion(root, 0, 32, reinterpret_cast<jbyte*>(root_hash.data()));
    if (env->ExceptionCheck()) return JNI_FALSE;
    DineroOrchardWitness* raw = nullptr;
    if (dinero_orchard_witness_decode_v1(bytes.data(), bytes.size(), cmx.data(),
            root_hash.data(), static_cast<uint64_t>(leaf_count), &raw) != DINERO_ORCHARD_OK ||
        raw == nullptr) {
        if (raw != nullptr) (void)dinero_orchard_witness_free_v1(raw);
        return JNI_FALSE;
    }
    std::unique_ptr<DineroOrchardWitness, decltype(&dinero_orchard_witness_free_v1)> witness(
        raw, dinero_orchard_witness_free_v1);
    DineroOrchardWitnessFacts facts{};
    const auto status = dinero_orchard_witness_facts_v1(witness.get(), &facts);
    return status == DINERO_ORCHARD_OK && facts.leaf_count == static_cast<uint64_t>(leaf_count) &&
        facts.position == static_cast<uint32_t>(position) &&
        CRYPTO_memcmp(facts.root, root_hash.data(), 32) == 0 &&
        CRYPTO_memcmp(facts.commitment, cmx.data(), 32) == 0 ? JNI_TRUE : JNI_FALSE;
#else
    (void)env; (void)encoded; (void)commitment; (void)root;
    (void)leaf_count; (void)position;
    return JNI_FALSE;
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
