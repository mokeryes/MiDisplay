#pragma once
#include "SoftKvmProtocol.h"
#include "RustSynergyBridge.h"
#include <array>

namespace SoftKvm
{
    inline std::optional<KvmInputBatch> DecodeNativeBatchWithRust(uint8_t const* bytes, size_t len)
    {
        MdV2Batch header{};
        std::array<MdV2Record, kMaxBatchEvents> records;
        if (md_kvm_decode_v2(bytes, len, &header, records.data(), records.size()) != 0
            || header.count > records.size()) return std::nullopt;
        KvmInputBatch batch{};
        batch.sessionId = header.session_id;
        batch.batchFlags = header.flags;
        batch.events.reserve(header.count);
        if ((header.flags & kBatchFlagHasTimingTrailer) != 0)
        {
            auto& trailer = batch.timingTrailer.emplace();
            trailer.baseUnifiedTsUs = header.base_us;
            trailer.leaseStartUnifiedTsUs = header.lease_us;
            trailer.firstSourceSeq = header.first_seq;
            trailer.relOffsetUs.reserve(header.count);
        }
        for (size_t i = 0; i < header.count; ++i)
        {
            auto const& r = records[i];
            batch.events.push_back({ static_cast<InputEventKind>(r.kind), r.arg, r.code, r.x, r.y });
            if (batch.timingTrailer) batch.timingTrailer->relOffsetUs.push_back(r.offset_us);
        }
        return batch;
    }
}
