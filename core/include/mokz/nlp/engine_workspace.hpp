#pragma once

#include "mokz/input/kana_utils.hpp"
#include <cstddef>
#include <memory>
#include <reranker_engine.hpp>
#include <stage1_engine.hpp>
#include <string_view>

namespace mokz {

// Issue #20 / AUD-03: 英語判定文節のローマ字フォールバック・単文節検索・F6..F8 強制変換を
// 動的ヒープ確保ゼロかつ低スタック消費 (-Wstack-usage=8192 準拠) で完結させる固定長スクラッチ。
// kMaxPreeditBytes (4096B) 全域の濁音かな -> 半角カタカナ膨張 (UTF-8 3B -> 6B) を収容できる容量を確保する。
struct FallbackScratch {
    static constexpr size_t kBufCap      = kMaxPreeditBytes * 2u + 64u;
    static constexpr size_t kMaxSurfaces = 16;

    static_assert(kBufCap >= kMaxPreeditBytes * 2u + 64u,
                  "FallbackScratch::kBufCap must cover full preedit voiced halfwidth kana expansion");

    char                     kanaBuf[kBufCap];
    char                     kataBuf[kBufCap];
    char                     halfKataBuf[kBufCap];
    std::string_view         exactSurfaces[kMaxSurfaces];
    std::string_view         japaneseTopN[kMaxSurfaces];
    hp_ime::EnAlignmentMeta  alignMetaBuf[hp_ime::Stage1Engine::kMaxChars];
};

// セッション単位（またはスレッド単位）で保持するヒープ確保スクラッチパッド。
// 変換実行時のスタック消費を数 KiB 以下に抑えつつ、並列変換を完全ロックフリーにする。
class EngineWorkspace {
public:
    EngineWorkspace()
        : stage1_(std::make_unique<hp_ime::Stage1Workspace>()),
          reranker_(std::make_unique<hp_ime::RerankerWorkspace>()),
          fallback_(std::make_unique<FallbackScratch>()) {}

    hp_ime::Stage1Workspace& stage1() noexcept { return *stage1_; }
    hp_ime::RerankerWorkspace& reranker() noexcept { return *reranker_; }
    FallbackScratch& fallback() noexcept { return *fallback_; }

private:
    std::unique_ptr<hp_ime::Stage1Workspace>   stage1_;
    std::unique_ptr<hp_ime::RerankerWorkspace> reranker_;
    std::unique_ptr<FallbackScratch>           fallback_;
};

} // namespace mokz
