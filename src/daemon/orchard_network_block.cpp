#include "daemon/orchard_network_block.h"
#include "daemon/daemon_context.h"
#include "daemon/p2p_message.h"
#include "daemon/block_relay_manager.h"
#include "daemon/services/block_ingress_service.h"
#include "daemon/services/chainstate_service.h"
#include "consensus/block_download_scheduler.h"
#include "consensus/block_index.h"
#include "consensus/header_chain.h"
#include "consensus/orchard_profile.h"
#include "p2p/block_download_scheduler.h"
#include "consensus/limits.h"
#include "crypto/sha256.h"
#include "util/hex.h"
#include <optional>

namespace dinero {
std::optional<InventoryType> SelectBlockRequestInventory(const uint256& hash,
    bool stateless, bool store_only_backfill, std::optional<uint32_t> expected_height) {
    try {
        const auto profile=Params();
        if (!consensus::OrchardProfileConfigurationValid(profile)) return std::nullopt;
        // Full storage and store-only history backfill retain their established
        // raw-body requests. Backfill does not acknowledge canonical acceptance.
        if (!stateless || store_only_backfill) return InventoryType::MSG_BLOCK;
        if (profile.orchard_activation_height==UINT32_MAX)
            return InventoryType::MSG_UTREEXO_BLOCK;
        const auto* context=DaemonContext::instance();
        if (!context) return std::nullopt;
        const auto headers=context->header_chain;
        const auto source=context->chainstate;
        if (!headers || !source) return std::nullopt;
        consensus::HeaderIndexEntry header{};
        if (!headers->GetHeaderCopy(hash,header) || header.hash!=hash ||
            header.header.GetHash()!=hash || header.height==0 ||
            header.height>uint32_t(INT32_MAX) ||
            (expected_height && *expected_height!=header.height)) return std::nullopt;
        const bool orchard=consensus::OrchardActiveForHeight(profile,header.height);
        // The parallel scheduler invokes this under its request queue mutex.
        // Do not acquire the selected-chain/lifetime owner here. This chooses
        // only a wire format; ReceiveOrchardNetworkBlock separately checks the
        // actual storage owner before storage, queueing or acknowledgment.
        if (DaemonContext::instance()!=context || context->header_chain!=headers ||
            context->chainstate!=source) return std::nullopt;
        // Orchard's typed envelope includes its own required proof material.
        // Historical stateless blocks still require the legacy proof envelope.
        return orchard?InventoryType::MSG_BLOCK:InventoryType::MSG_UTREEXO_BLOCK;
    } catch (...) { return std::nullopt; }
}

const char* BlockRequestInventoryName(InventoryType type) {
    switch (type) {
        case InventoryType::MSG_BLOCK: return "MSG_BLOCK";
        case InventoryType::MSG_UTREEXO_BLOCK: return "MSG_UTREEXO_BLOCK";
        default: return "another inventory type";
    }
}

NetworkBlockClassification ClassifyNetworkBlock(std::span<const uint8_t> bytes) {
    try {
        if (!consensus::OrchardProfileConfigurationValid(Params())) return {};
        // Preserve historical network handling while the release is unset.
        if (Params().orchard_activation_height == UINT32_MAX)
            return {NetworkBlockFamily::Historical,{},0};
        if (bytes.size()<128 || bytes.size()>consensus::MAX_BLOCK_WEIGHT) return {};
        const auto header=BlockHeader::Deserialize(std::vector<uint8_t>(bytes.begin(),bytes.begin()+128));
        const auto* context=DaemonContext::instance();
        if (!header || !context) return {};
        const auto source=context->chainstate;
        const auto headers=context->header_chain;
        if (!source) return {};
        std::optional<uint32_t> height;
        {
            auto selected=source->AcquireBlockIngressActivationLock();
            auto* db=source->GetChainDB();
            if (!db) return {};
            const auto parent=db->getBlockHeight(header->prev_block_hash);
            if (parent.ok()) {
                if (*parent<0 || *parent>=INT32_MAX) return {};
                height=static_cast<uint32_t>(*parent)+1;
            } else if (parent.status()!=Status::NotFound) return {};
        }
        // Header-first downloads can precede canonical storage of the parent.
        // Copy only value fields; never follow a selector-owned parent pointer.
        if (headers) {
            consensus::HeaderIndexEntry child{};
            if (headers->GetHeaderCopy(header->GetHash(),child)) {
                if (child.hash!=header->GetHash() || child.header.GetHash()!=child.hash ||
                    child.prev_hash!=header->prev_block_hash || child.height==0 ||
                    child.height>uint32_t(INT32_MAX) || (height && *height!=child.height)) return {};
                height=child.height;
            }
        }
        if (!height || DaemonContext::instance()!=context || context->chainstate!=source ||
            context->header_chain!=headers) return {};
        return {consensus::OrchardActiveForHeight(Params(),*height)
            ? NetworkBlockFamily::Orchard : NetworkBlockFamily::Historical,*header,*height};
    } catch (...) { return {}; }
}

OrchardNetworkDisposition ReceiveOrchardNetworkBlock(
    const std::string& peer,const std::vector<uint8_t>& bytes,bool stateless) {
    try {
        const auto block=ClassifyNetworkBlock(bytes);
        if (block.family!=NetworkBlockFamily::Orchard)
            return OrchardNetworkDisposition::Refused;
        const auto* context=DaemonContext::instance();
        if (!context) return OrchardNetworkDisposition::Refused;
        const auto source=context->chainstate;
        const auto headers=context->header_chain;
        const auto downloads=context->block_download;
        const auto relay=context->block_relay;
        // A stateless flag is not ownership. Require the service's actual storage
        // mode, then release that check before any scheduler or queue waiting.
        // Stored bodies remain partial; only the canonical result acknowledges.
        if (!source || !relay || !source->MatchesOrchardNetworkStorageMode(stateless))
            return OrchardNetworkDisposition::Refused;
        const auto hash=block.header.GetHash();
        uint256 copy;
        crypto::CSHA256().Write(bytes.data(),bytes.size()).Finalize(copy.data);
        auto& refusals=source->OrchardRefusals();
        if (refusals.IgnoresDelivery(peer,hash,copy,OrchardRefusedBlocks::Clock::now()))
            return OrchardNetworkDisposition::Refused;
        const bool known=downloads && downloads->IsBlockKnown(hash);
        const bool requested=relay->IsBlockDownloadInFlight(hash);
        bool backlog=false;
        if (headers) {
            consensus::HeaderIndexEntry best{};
            const bool have_best=headers->GetBestHeaderCopy(best);
            auto selected=source->AcquireBlockIngressActivationLock();
            const auto* tip=source->GetActiveTip();
            if (!tip || tip->height<0) return OrchardNetworkDisposition::Refused;
            backlog=have_best && best.height>static_cast<uint32_t>(tip->height);
        }
        const bool syncing=downloads && (!downloads->IsFullySynchronized() || backlog);
        if (syncing && !known && !requested) return OrchardNetworkDisposition::Refused;
        if (DaemonContext::instance()!=context || context->chainstate!=source ||
            context->header_chain!=headers || context->block_download!=downloads ||
            context->block_relay!=relay) return OrchardNetworkDisposition::Refused;
        // This copy is taken. Remember who sent these exact bytes: should the
        // proof in them turn out to be damaged, that peer is not listened to
        // again for this block for a while, or it could keep replacing good
        // copies with bad ones.
        refusals.RecordSender(peer,copy);
        if (known) {
            if (!downloads->OnOrchardBlockReceived(bytes)) return OrchardNetworkDisposition::Refused;
            // Storage is an honest partial result even if a later drain fails.
            try { downloads->Tick(); } catch (...) {}
            return OrchardNetworkDisposition::Stored;
        }
        return relay->ReceiveOrchardBlock(peer,bytes);
    } catch (...) { return OrchardNetworkDisposition::Refused; }
}

OrchardNetworkDisposition SubmitDownloadedOrchardBlock(
    const std::shared_ptr<ChainstateService>& source,
    const std::shared_ptr<BlockIngressService>& ingress,
    const std::shared_ptr<BlockDownloadScheduler>& parallel,
    const std::vector<uint8_t>& bytes,const uint256& hash,uint32_t height) {
    auto disposition=OrchardNetworkDisposition::Refused;
    try {
        const auto* context=DaemonContext::instance();
        if (!source || !ingress || !ingress->IsHealthy() || !context ||
            context->chainstate!=source || context->block_ingress!=ingress.get() ||
            context->parallel_block_download!=parallel) return OrchardNetworkDisposition::Refused;
        const auto classified=ClassifyNetworkBlock(bytes);
        if (classified.family!=NetworkBlockFamily::Orchard ||
            classified.header.GetHash()!=hash || classified.height!=height) return OrchardNetworkDisposition::Refused;
        const auto result=ingress->SubmitHex(util::hex(bytes),BlockOrigin::P2P);
        if (result.block_hash!=hash || result.height!=height) return OrchardNetworkDisposition::Refused;
        if (result.retained() && !result.connected && !result.relayed)
            return OrchardNetworkDisposition::Stored;
        if (result.code==BlockRejectCode::DAMAGED_PROOF_COPY) return OrchardNetworkDisposition::Damaged;
        // Asked for by name, not read off the reject code: the same codes also
        // answer a copy whose framing is wrong, which is no verdict.
        if (!result.accepted() && source->IsOnRefusedOrchardBranch(hash)) return OrchardNetworkDisposition::Invalid;
        if (!result.accepted() || !result.connected) return OrchardNetworkDisposition::Refused;
        disposition=OrchardNetworkDisposition::Connected;
        if (parallel) parallel->notifyBlockReceived(hash);
    } catch (...) { /* Terminal bookkeeping cannot undo canonical acceptance. */ }
    return disposition;
}
OrchardNetworkDisposition SubmitDownloadedCompactOrchardBlock(
    const std::shared_ptr<ChainstateService>& source,
    const std::shared_ptr<BlockIngressService>& ingress,
    const std::shared_ptr<BlockDownloadScheduler>& parallel,
    const std::vector<uint8_t>& bytes,const uint256& hash,uint32_t height) {
    try {
        if (!source || !source->MatchesOrchardNetworkStorageMode(true))
            return OrchardNetworkDisposition::Refused;
        return SubmitDownloadedOrchardBlock(source,ingress,parallel,bytes,hash,height);
    } catch (...) { return OrchardNetworkDisposition::Refused; }
}
consensus::ConnectBlockResult DrainResultForOrchardDisposition(OrchardNetworkDisposition disposition) {
    switch (disposition) {
        case OrchardNetworkDisposition::Connected: return consensus::ConnectBlockResult::CONNECTED;
        case OrchardNetworkDisposition::Stored: return consensus::ConnectBlockResult::ACCEPTED_NOT_ACTIVE;
        case OrchardNetworkDisposition::Invalid: return consensus::ConnectBlockResult::INVALID;
        // Forgets the copy and requests the block again.
        case OrchardNetworkDisposition::Damaged: return consensus::ConnectBlockResult::UNREADABLE_BODY;
        case OrchardNetworkDisposition::Refused: break;
    }
    return consensus::ConnectBlockResult::TEMPORARY_FAIL;
}
bool AcceptDownloadedOrchardBlock(
    const std::shared_ptr<ChainstateService>& source,
    const std::shared_ptr<BlockIngressService>& ingress,
    const std::shared_ptr<BlockDownloadScheduler>& parallel,
    const std::vector<uint8_t>& bytes,const uint256& hash,uint32_t height) {
    return SubmitDownloadedOrchardBlock(source,ingress,parallel,bytes,hash,height)==OrchardNetworkDisposition::Connected;
}
bool AnnounceAcceptedOrchardBlock(const std::shared_ptr<ChainstateService>& source,
                                 const BlockAcceptResult& result) noexcept {
    try {
        const auto* context=DaemonContext::instance();
        if (!source || !result.accepted() || !result.connected || result.height>UINT32_MAX ||
            !context || context->chainstate!=source) return false;
        const auto relay=context->block_relay;
        return relay && relay->AnnounceOrchardBlock(result.block_hash,static_cast<uint32_t>(result.height));
    } catch (...) { return false; }
}
} // namespace dinero
