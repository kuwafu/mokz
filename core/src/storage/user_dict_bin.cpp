#include "mokz/storage/user_dict_bin.hpp"

#include "mokz/input/kana_utils.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/storage/storage_checksum.hpp"
#include "mokz/storage/user_dict.hpp"
#include <stage1_engine.hpp>

#include <algorithm>
#include <cstring>
#include <limits>
#include <unordered_map>

namespace mokz {

namespace {

bool inBoundsU64(uint64_t off, uint64_t len, size_t total) noexcept {
    return off <= static_cast<uint64_t>(total) && len <= static_cast<uint64_t>(total) - off;
}

bool safeMulU64(uint64_t a, uint64_t b, uint64_t& out) noexcept {
    if (a != 0u && b > (std::numeric_limits<uint64_t>::max)() / a) {
        return false;
    }
    out = a * b;
    return true;
}

size_t mappedUserDictMatchPrefixes(const void* ctx,
                                   std::string_view yomiTail,
                                   uint32_t* outIdx,
                                   size_t* outYomiBytes,
                                   size_t maxOut) noexcept {
    const auto* ud = static_cast<const MappedUserDict*>(ctx);
    if (ud == nullptr) {
        return 0u;
    }
    return ud->matchPrefixes(yomiTail, outIdx, outYomiBytes, maxOut);
}

hp_ime::UserDictNode mappedUserDictGetNode(const void* ctx, uint32_t idx) noexcept {
    const auto* ud = static_cast<const MappedUserDict*>(ctx);
    if (ud == nullptr) {
        return {};
    }
    std::string_view surface;
    uint16_t lid = 0u;
    uint16_t rid = 0u;
    int16_t cost = 0;
    int16_t boostQ8 = 0;
    if (!ud->getEntryByIndex(idx, surface, lid, rid, cost, boostQ8)) {
        return {};
    }
    return hp_ime::UserDictNode{surface, lid, rid, cost};
}

} // namespace

bool MappedUserDict::compileToFileAtomically(const std::filesystem::path& dstPath,
                                             const std::vector<UserDictEntry>& entries,
                                             uint64_t generation,
                                             std::string* outError) noexcept {
    if (dstPath.empty()) {
        if (outError) *outError = "user_dict.bin destination path is empty";
        return false;
    }
    try {
        // 読み -> 表記 の安定昇順でソートコピー（同一読みを連続配置）
        std::vector<const UserDictEntry*> sorted;
        sorted.reserve(entries.size());
        for (const auto& e : entries) {
            if (e.yomi.empty() || e.surface.empty()) continue;
            if (e.yomi.size() > (std::numeric_limits<uint16_t>::max)() ||
                e.surface.size() > (std::numeric_limits<uint16_t>::max)()) {
                continue;
            }
            sorted.push_back(&e);
        }
        std::stable_sort(sorted.begin(), sorted.end(),
                         [](const UserDictEntry* a, const UserDictEntry* b) {
                             if (a->yomi != b->yomi) return a->yomi < b->yomi;
                             return a->surface < b->surface;
                         });

        std::vector<ReadingBucket> readings;
        std::vector<UserDictBinEntry> binEntries;
        binEntries.reserve(sorted.size());

        std::string pool;
        pool.reserve(sorted.size() * 24u + 64u);
        std::unordered_map<std::string_view, uint32_t> poolOffsets;
        poolOffsets.reserve(sorted.size() * 2u + 16u);

        auto intern = [&](std::string_view sv) -> uint32_t {
            const auto it = poolOffsets.find(sv);
            if (it != poolOffsets.end()) {
                return it->second;
            }
            const uint32_t off = static_cast<uint32_t>(pool.size());
            pool.append(sv.data(), sv.size());
            pool.push_back('\0');
            poolOffsets.emplace(std::string_view(pool.data() + off, sv.size()), off);
            return off;
        };

        for (size_t i = 0; i < sorted.size();) {
            const std::string_view curYomi = sorted[i]->yomi;
            size_t j = i;
            while (j < sorted.size() && sorted[j]->yomi == curYomi) {
                ++j;
            }
            const size_t groupCount = j - i;
            if (groupCount > (std::numeric_limits<uint16_t>::max)()) {
                if (outError) *outError = "too many entries for single reading";
                return false;
            }
            const uint32_t yomiOff = intern(curYomi);
            ReadingBucket bucket{};
            bucket.yomi_off        = yomiOff;
            bucket.yomi_len        = static_cast<uint16_t>(curYomi.size());
            bucket.entry_count     = static_cast<uint16_t>(groupCount);
            bucket.first_entry_idx = static_cast<uint32_t>(binEntries.size());
            bucket.reserved        = 0u;
            readings.push_back(bucket);

            for (size_t k = i; k < j; ++k) {
                const UserDictEntry& e = *sorted[k];
                const uint32_t surfOff = intern(e.surface);
                UserDictBinEntry be{};
                be.surface_off    = surfOff;
                be.surface_len    = static_cast<uint16_t>(e.surface.size());
                be.left_pos_id    = e.leftPosId;
                be.right_pos_id   = e.rightPosId;
                be.stage1_cost    = e.cost;
                be.score_boost_q8 = 0;
                be.flags          = 0u;
                binEntries.push_back(be);
            }
            i = j;
        }

        const uint64_t readingTableOff = storage::alignUp64(sizeof(UserDictBinHeader));
        const uint64_t readingBytes    = static_cast<uint64_t>(readings.size()) * sizeof(ReadingBucket);
        const uint64_t entryTableOff   = storage::alignUp64(readingTableOff + readingBytes);
        const uint64_t entryBytes      = static_cast<uint64_t>(binEntries.size()) * sizeof(UserDictBinEntry);
        const uint64_t stringPoolOff   = storage::alignUp64(entryTableOff + entryBytes);
        const uint64_t stringPoolSize  = static_cast<uint64_t>(pool.size());
        const uint64_t totalSize       = storage::alignUp64(stringPoolOff + stringPoolSize);

        if (totalSize > kMaxFileBytes ||
            stringPoolSize > (std::numeric_limits<uint32_t>::max)()) {
            if (outError) *outError = "user_dict.bin exceeds size limit";
            return false;
        }

        std::vector<uint8_t> buf(static_cast<size_t>(totalSize), 0u);
        if (!readings.empty()) {
            std::memcpy(buf.data() + readingTableOff, readings.data(), static_cast<size_t>(readingBytes));
        }
        if (!binEntries.empty()) {
            std::memcpy(buf.data() + entryTableOff, binEntries.data(), static_cast<size_t>(entryBytes));
        }
        if (!pool.empty()) {
            std::memcpy(buf.data() + stringPoolOff, pool.data(), static_cast<size_t>(stringPoolSize));
        }

        UserDictBinHeader hdr{};
        std::memcpy(hdr.magic, kMagic, sizeof(kMagic));
        hdr.version           = kFormatVer;
        hdr.flags             = 0u;
        hdr.generation        = generation;
        hdr.entry_count       = static_cast<uint32_t>(binEntries.size());
        hdr.reading_count     = static_cast<uint32_t>(readings.size());
        hdr.reading_table_off = readingTableOff;
        hdr.entry_table_off   = entryTableOff;
        hdr.string_pool_off   = stringPoolOff;
        hdr.string_pool_size  = static_cast<uint32_t>(stringPoolSize);
        hdr.payload_crc32c    = storage::computeCrc32c(
            buf.data() + readingTableOff, static_cast<size_t>(totalSize - readingTableOff));
        std::memcpy(buf.data(), &hdr, sizeof(hdr));

        if (!platform::writePrivateFileAtomically(dstPath, buf.data(), buf.size())) {
            if (outError) *outError = "failed to write user_dict.bin atomically";
            return false;
        }
        return true;
    } catch (...) {
        if (outError) *outError = "unexpected exception while compiling user_dict.bin";
        return false;
    }
}

bool validateUserDictHeaderAndPayload(const uint8_t* base,
                                      size_t total,
                                      UserDictBinHeader& outHdr) noexcept {
    if (base == nullptr || total < sizeof(UserDictBinHeader) ||
        total > MappedUserDict::kMaxFileBytes) {
        return false;
    }

    std::memcpy(&outHdr, base, sizeof(outHdr));
    if (std::memcmp(outHdr.magic, MappedUserDict::kMagic, sizeof(MappedUserDict::kMagic)) != 0 ||
        outHdr.version != MappedUserDict::kFormatVer) {
        return false;
    }
    if ((outHdr.reading_table_off & 63ULL) != 0ULL ||
        (outHdr.entry_table_off & 63ULL) != 0ULL ||
        (outHdr.string_pool_off & 63ULL) != 0ULL ||
        outHdr.reading_table_off < sizeof(UserDictBinHeader)) {
        return false;
    }

    uint64_t readingBytes = 0u;
    uint64_t entryBytes   = 0u;
    if (!safeMulU64(outHdr.reading_count, sizeof(ReadingBucket), readingBytes) ||
        !safeMulU64(outHdr.entry_count, sizeof(UserDictBinEntry), entryBytes) ||
        !inBoundsU64(outHdr.reading_table_off, readingBytes, total) ||
        !inBoundsU64(outHdr.entry_table_off, entryBytes, total) ||
        !inBoundsU64(outHdr.string_pool_off, outHdr.string_pool_size, total) ||
        outHdr.reading_table_off + readingBytes > outHdr.entry_table_off ||
        outHdr.entry_table_off + entryBytes > outHdr.string_pool_off) {
        return false;
    }

    const uint32_t actualCrc = storage::computeCrc32c(
        base + outHdr.reading_table_off,
        static_cast<size_t>(total - outHdr.reading_table_off));
    return actualCrc == outHdr.payload_crc32c;
}

bool MappedUserDict::probeGeneration(const std::filesystem::path& path,
                                     uint64_t& outGeneration) noexcept {
    outGeneration = 0u;
    platform::MappedFile probe;
    if (!probe.open(path, false)) {
        return false;
    }
    UserDictBinHeader hdr{};
    if (!validateUserDictHeaderAndPayload(
            static_cast<const uint8_t*>(probe.data()), probe.size(), hdr)) {
        return false;
    }
    outGeneration = hdr.generation;
    return true;
}

std::shared_ptr<const MappedUserDict> MappedUserDict::open(const std::filesystem::path& path) noexcept {
    try {
        auto obj = std::make_shared<MappedUserDict>();
        if (!obj->file_.open(path, false)) {
            return nullptr;
        }
        const size_t total = obj->file_.size();
        const auto* base = static_cast<const uint8_t*>(obj->file_.data());
        UserDictBinHeader validatedHdr{};
        if (!validateUserDictHeaderAndPayload(base, total, validatedHdr)) {
            return nullptr;
        }

        const auto* hdr = reinterpret_cast<const UserDictBinHeader*>(base);

        obj->header_     = hdr;
        obj->readings_   = reinterpret_cast<const ReadingBucket*>(base + hdr->reading_table_off);
        obj->entries_    = reinterpret_cast<const UserDictBinEntry*>(base + hdr->entry_table_off);
        obj->stringPool_ = reinterpret_cast<const char*>(base + hdr->string_pool_off);
        obj->stringSize_ = hdr->string_pool_size;

        // 全バケットとエントリの範囲検証・最大読み長計算
        size_t maxYomi = 0u;
        std::string_view prevYomi;
        for (uint32_t i = 0u; i < hdr->reading_count; ++i) {
            const ReadingBucket& b = obj->readings_[i];
            if (!inBoundsU64(b.yomi_off, static_cast<uint64_t>(b.yomi_len) + 1u, obj->stringSize_)) {
                return nullptr;
            }
            if (!inBoundsU64(b.first_entry_idx, b.entry_count, hdr->entry_count)) {
                return nullptr;
            }
            const std::string_view curYomi(obj->stringPool_ + b.yomi_off, b.yomi_len);
            if (i > 0u && curYomi <= prevYomi) {
                return nullptr;
            }
            prevYomi = curYomi;
            if (b.yomi_len > maxYomi) {
                maxYomi = b.yomi_len;
            }
        }
        for (uint32_t i = 0u; i < hdr->entry_count; ++i) {
            const UserDictBinEntry& e = obj->entries_[i];
            if (!inBoundsU64(e.surface_off, static_cast<uint64_t>(e.surface_len) + 1u, obj->stringSize_)) {
                return nullptr;
            }
        }

        obj->maxYomiBytes_ = maxYomi;
        return obj;
    } catch (...) {
        return nullptr;
    }
}

std::string_view MappedUserDict::poolString(uint32_t off, uint16_t len) const noexcept {
    if (stringPool_ == nullptr || off + static_cast<size_t>(len) > stringSize_) {
        return {};
    }
    return std::string_view(stringPool_ + off, len);
}

const ReadingBucket* MappedUserDict::findBucketExact(std::string_view yomi) const noexcept {
    if (!isValid() || header_->reading_count == 0u || yomi.empty()) {
        return nullptr;
    }
    size_t lo = 0u;
    size_t hi = header_->reading_count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        const ReadingBucket& b = readings_[mid];
        const std::string_view key = poolString(b.yomi_off, b.yomi_len);
        if (key < yomi) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo >= header_->reading_count) {
        return nullptr;
    }
    const ReadingBucket& b = readings_[lo];
    return (poolString(b.yomi_off, b.yomi_len) == yomi) ? &b : nullptr;
}

std::vector<std::string> MappedUserDict::getExact(std::string_view yomi) const {
    std::vector<std::string> out;
    const ReadingBucket* b = findBucketExact(yomi);
    if (b == nullptr) {
        return out;
    }
    out.reserve(b->entry_count);
    for (uint16_t k = 0u; k < b->entry_count; ++k) {
        const UserDictBinEntry& e = entries_[b->first_entry_idx + k];
        out.emplace_back(poolString(e.surface_off, e.surface_len));
    }
    return out;
}

std::vector<std::string> MappedUserDict::getPrefix(std::string_view prefix, size_t maxResults) const {
    std::vector<std::string> out;
    if (!isValid() || header_->reading_count == 0u || prefix.empty() || maxResults == 0u) {
        return out;
    }
    size_t lo = 0u;
    size_t hi = header_->reading_count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        const ReadingBucket& b = readings_[mid];
        if (poolString(b.yomi_off, b.yomi_len) < prefix) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    for (size_t i = lo; i < header_->reading_count && out.size() < maxResults; ++i) {
        const ReadingBucket& b = readings_[i];
        const std::string_view key = poolString(b.yomi_off, b.yomi_len);
        if (key.size() < prefix.size() || key.compare(0u, prefix.size(), prefix) != 0) {
            break;
        }
        for (uint16_t k = 0u; k < b.entry_count && out.size() < maxResults; ++k) {
            const UserDictBinEntry& e = entries_[b.first_entry_idx + k];
            out.emplace_back(poolString(e.surface_off, e.surface_len));
        }
    }
    return out;
}

bool MappedUserDict::findScoreBoostQ8(std::string_view yomi,
                                      std::string_view surface,
                                      int16_t& outBoostQ8) const noexcept {
    outBoostQ8 = 0;
    const ReadingBucket* b = findBucketExact(yomi);
    if (b == nullptr || surface.empty()) {
        return false;
    }
    for (uint16_t k = 0u; k < b->entry_count; ++k) {
        const UserDictBinEntry& e = entries_[b->first_entry_idx + k];
        if (poolString(e.surface_off, e.surface_len) == surface) {
            outBoostQ8 = e.score_boost_q8;
            return true;
        }
    }
    return false;
}

size_t MappedUserDict::matchPrefixes(std::string_view yomiTail,
                                     uint32_t* outIdx,
                                     size_t* outYomiBytes,
                                     size_t maxOut) const noexcept {
    if (!isValid() || outIdx == nullptr || outYomiBytes == nullptr || maxOut == 0u ||
        yomiTail.empty() || maxYomiBytes_ == 0u) {
        return 0u;
    }
    size_t count = 0u;
    const size_t limitBytes = std::min(yomiTail.size(), maxYomiBytes_);
    size_t pos = 0u;
    while (pos < limitBytes && count < maxOut) {
        const size_t step = KanaUtils::nextUtf8Step(yomiTail, pos);
        if (step == 0u) break;
        pos += step;
        if (pos > limitBytes) break;

        const ReadingBucket* b = findBucketExact(yomiTail.substr(0u, pos));
        if (b == nullptr) continue;
        for (uint16_t k = 0u; k < b->entry_count && count < maxOut; ++k) {
            outIdx[count]       = b->first_entry_idx + k;
            outYomiBytes[count] = pos;
            ++count;
        }
    }
    return count;
}

bool MappedUserDict::getEntryByIndex(uint32_t idx,
                                     std::string_view& outSurface,
                                     uint16_t& outLeftPosId,
                                     uint16_t& outRightPosId,
                                     int16_t& outCost,
                                     int16_t& outBoostQ8) const noexcept {
    if (!isValid() || idx >= header_->entry_count) {
        return false;
    }
    const UserDictBinEntry& e = entries_[idx];
    outSurface    = poolString(e.surface_off, e.surface_len);
    outLeftPosId  = e.left_pos_id;
    outRightPosId = e.right_pos_id;
    outCost       = e.stage1_cost;
    outBoostQ8    = e.score_boost_q8;
    return true;
}

hp_ime::UserDictView MappedUserDict::makeStage1View() const noexcept {
    if (!isValid() || header_->entry_count == 0u) {
        return {};
    }
    return hp_ime::UserDictView{this, &mappedUserDictMatchPrefixes, &mappedUserDictGetNode};
}

} // namespace mokz
