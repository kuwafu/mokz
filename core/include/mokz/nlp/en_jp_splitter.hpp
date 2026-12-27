#pragma once

#include "mokz/engine_runtime.hpp"
#include "mokz/nlp/engine_workspace.hpp"
#include <cstddef>
#include <string>
#include <string_view>

namespace mokz {

// Issue #9: Shift + 大文字起点の日英自動判別スプリッタ。
// 例: "GitHubwotsukau" -> englishPart="GitHub", kanaPart="をつかう"
//     "Windowsnosettei" -> englishPart="Windows", kanaPart="のせってい"
//     "Applenitsuite" -> englishPart="Apple", kanaPart="について"
// 純粋な英単語 ("GitHub", "Apple", "Chrome", "Windows", "v1.2-rc!" 等) は分割しない。
class EnglishJapaneseSplitter {
public:
    struct SplitResult {
        std::string englishPart;
        std::string kanaPart;
        size_t      splitByteOffset = 0;
    };

    // Shift+大文字起点の連続 ASCII トークンから「英語部分」と「日本語かな部分」の境界を自動判別する。
    // liveTypingMode == true の場合は入力途中の誤切替を防ぐため保守的なしきい値で判定する。
    static bool splitMixedToken(std::string_view token,
                                const EngineRuntime& runtime,
                                EngineWorkspace& ws,
                                SplitResult& out,
                                bool liveTypingMode = false);
};

} // namespace mokz
