#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace mokz {

// 組み込み括弧・記号・ギリシア文字変換辞書（Issue #11 / #23）。
// キーボード配列外の括弧（『』【】〈〉《》〔〕等）、一般記号（・※〒→等）、
// およびギリシア文字全 24 文字（大文字・小文字・語末シグマ ς、"ぎりしゃ" 全種展開）を
// 読み（"かっこ", "にじゅうかぎかっこ", "きごう", "あるふぁ", "ぎりしゃ" 等）および記号キー（"「", "」" 等）から
// O(log N) 二分探索・ゼロヒープ確保で取得する。
class SymbolDict {
public:
    struct LookupView {
        const std::string_view* items = nullptr;
        size_t                  count = 0;
        bool                    highPriority = false; // true なら第1候補直後から優先配置
    };

    static LookupView lookupView(std::string_view yomi) noexcept;

    template <class Fn>
    static bool forEachSymbol(std::string_view yomi, size_t maxCount, Fn&& fn, bool* outHighPriority = nullptr) {
        if (maxCount == 0 || yomi.empty()) return false;
        const LookupView view = lookupView(yomi);
        if (view.count == 0 || view.items == nullptr) return false;
        if (outHighPriority) *outHighPriority = view.highPriority;
        const size_t n = (view.count < maxCount) ? view.count : maxCount;
        for (size_t i = 0; i < n; ++i) {
            fn(view.items[i]);
        }
        return true;
    }

    static std::vector<std::string> lookup(std::string_view yomi, size_t maxCount = 64) {
        std::vector<std::string> out;
        forEachSymbol(yomi, maxCount, [&](std::string_view s) {
            out.emplace_back(s);
        });
        return out;
    }

    static size_t entryCount() noexcept;
};

} // namespace mokz
