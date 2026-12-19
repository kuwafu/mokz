#pragma once

#include "test_framework.hpp"

#include "mokz/engine_runtime.hpp"
#include "mokz/nlp/en_jp_splitter.hpp"
#include "mokz/nlp/single_kanji_dict.hpp"
#include "mokz/nlp/viterbi.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/session/candidate_builder.hpp"
#include "mokz/session/mokz_session.hpp"
#include <dict_format.hpp>
#include <kenlm4_format.hpp>
#include <reranker_format.hpp>
#include <marisa.h>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>
#include <vector>


namespace mokz_session_test {

inline mokz::KeyEvent asciiKey(char c, uint8_t mods = mokz::KeyMod_None) {
    return mokz::KeyEvent{mokz::KeyCode::PrintableAscii, mods, c};
}

inline mokz::KeyEvent specialKey(mokz::KeyCode code, uint8_t mods = mokz::KeyMod_None) {
    return mokz::KeyEvent{code, mods, 0};
}

inline std::string joinPreedit(const mokz::SessionOutput& out) {
    std::string s;
    for (const auto& seg : out.preeditSegments) s += seg.text;
    return s;
}

inline bool hasNoDuplicates(const std::vector<std::string>& items) {
    std::unordered_set<std::string> seen;
    for (const auto& item : items) {
        if (!seen.insert(item).second) return false;
    }
    return true;
}

inline bool buildRichSyntheticModels(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    struct Entry {
        std::string yomi;
        std::string surface;
        uint16_t lid;
        uint16_t rid;
        int16_t cost;
    };

    std::vector<Entry> entries = {
        // 連文節・基本語
        {"きょう", "今日", 1, 1, 100},
        {"きょう", "京", 1, 1, 600},
        {"は", "は", 2, 2, 50},
        {"いい", "良い", 3, 3, 120},
        {"てんき", "天気", 1, 1, 110},
        {"ぎりしゃ", "ギリシャ", 1, 1, 110},
        {"です", "です", 4, 4, 60},
        {"の", "の", 2, 2, 50},
        {"を", "を", 2, 2, 50},
        {"と", "と", 2, 2, 50},
        {"に", "に", 2, 2, 50},
        {"つくる", "作る", 3, 3, 120},
        {"かんじ", "漢字", 1, 1, 100},
        {"かんじ", "感じ", 1, 1, 200},
        {"かんじ", "幹事", 1, 1, 300},
        // さきか？ -> 先か / あるな。 -> あるな。 / じゃな。 -> じゃな。
        {"さき", "先", 1, 1, 120},
        {"さき", "咲き", 3, 3, 1500},
        {"さき", "崎", 1, 1, 500},
        {"さきか", "サキカ", 1, 1, 9800},
        {"さきか", "先夏", 1, 1, 9500},
        {"か", "か", 2, 2, 80},
        {"ある", "ある", 3, 3, 100},
        {"ある", "有る", 3, 3, 350},
        {"あるな", "アルナ", 1, 1, 9800},
        {"な", "な", 2, 2, 80},
        {"じゃ", "じゃ", 4, 4, 100},
        {"じゃ", "邪", 1, 1, 600},
        {"じゃな", "ジャナ", 1, 1, 9800},
        {"あっしりあ", "アッシリア", 1, 1, 100},
        {"あっしりあ", "あっしりあ", 1, 1, 500},
        {"あっ", "あっ", 1, 1, 120},
        {"しり", "知り", 3, 3, 120},
        {"って", "って", 2, 2, 60},
        {"どこだっけ", "どこだっけ", 1, 1, 120},
        {"？", "？", 7, 7, 50},
        {"。", "。", 7, 7, 50},
    };

    // 1文字目子音 'k' 予測テスト用に 55 語を追加（か・き・く・け・こ）
    const std::vector<std::pair<std::string, std::string>> kWords = {
        {"かさ", "傘"}, {"かいしゃ", "会社"}, {"かいぎ", "会議"}, {"かくにん", "確認"},
        {"かぞく", "家族"}, {"かばん", "鞄"}, {"かみ", "紙"}, {"からい", "辛い"},
        {"かわ", "川"}, {"かんがえ", "考え"}, {"かんきょう", "環境"}, {"かんたん", "簡単"},
        {"きかい", "機会"}, {"きせつ", "季節"}, {"きぶん", "気分"}, {"きぼう", "希望"},
        {"きまり", "決まり"}, {"きもち", "気持ち"}, {"きゃく", "客"}, {"きゅう", "急"},
        {"きょうかい", "教会"}, {"きょうしつ", "教室"}, {"きょく", "曲"}, {"きれい", "綺麗"},
        {"くうき", "空気"}, {"くすり", "薬"}, {"くだもの", "果物"}, {"くつ", "靴"},
        {"くに", "国"}, {"くもり", "曇り"}, {"くらい", "暗い"}, {"くるま", "車"},
        {"くろう", "苦労"}, {"くんれん", "訓練"}, {"けいかく", "計画"}, {"けいけん", "経験"},
        {"けいたい", "携帯"}, {"けっこん", "結婚"}, {"けっか", "結果"}, {"けむり", "煙"},
        {"けんこう", "健康"}, {"けんさく", "検索"}, {"けんしゅう", "研修"}, {"けんとう", "検討"},
        {"こえ", "声"}, {"こころ", "心"}, {"こたえ", "答え"}, {"ことば", "言葉"},
        {"こども", "子供"}, {"こまかい", "細かい"}, {"こめ", "米"}, {"これら", "これら"},
        {"こんかい", "今回"}, {"こんご", "今後"}, {"こんしゅう", "今週"},
    };
    int kCost = 150;
    for (const auto& [y, w] : kWords) {
        entries.push_back({y, w, 1, 1, static_cast<int16_t>(kCost)});
        kCost += 10;
    }

    // 単漢字・単語の辞書大放出テスト用に "こう" へ 180 件のエントリを追加（うち重複表記も含める）
    for (int i = 0; i < 180; ++i) {
        entries.push_back({
            "こう",
            "候" + std::to_string(i),
            1, 1,
            static_cast<int16_t>(200 + i)
        });
    }
    entries.push_back({"こう", "候0", 2, 2, 999}); // 意図的重複エントリ

    marisa::Keyset keyset;
    for (const auto& e : entries) {
        keyset.push_back(e.yomi.c_str(), e.yomi.size());
    }
    marisa::Trie trie;
    trie.build(keyset);

    const auto tmpMarisa = dir / "_tmp_rich.marisa";
    trie.save(tmpMarisa.string().c_str());
    std::vector<char> marisaBytes;
    {
        std::ifstream ifs(tmpMarisa, std::ios::binary | std::ios::ate);
        if (!ifs) return false;
        const auto sz = ifs.tellg();
        ifs.seekg(0);
        marisaBytes.resize(static_cast<size_t>(sz));
        ifs.read(marisaBytes.data(), sz);
    }
    std::filesystem::remove(tmpMarisa, ec);

    std::vector<std::vector<Entry>> byKeyId(trie.size());
    for (const auto& e : entries) {
        marisa::Agent agent;
        agent.set_query(e.yomi.c_str(), e.yomi.size());
        if (!trie.lookup(agent)) return false;
        byKeyId[agent.key().id()].push_back(e);
    }

    std::vector<uint32_t> tokenOffsets;
    std::vector<hp_ime::WordToken> tokens;
    std::vector<char> stringPool;
    tokenOffsets.reserve(trie.size() + 1);
    for (size_t kid = 0; kid < trie.size(); ++kid) {
        tokenOffsets.push_back(static_cast<uint32_t>(tokens.size()));
        for (const auto& e : byKeyId[kid]) {
            hp_ime::WordToken tok{};
            tok.string_offset = static_cast<uint32_t>(stringPool.size());
            tok.left_pos_id   = e.lid;
            tok.right_pos_id  = e.rid;
            tok.cost          = e.cost;
            tok.flags         = 0;
            tokens.push_back(tok);
            stringPool.insert(stringPool.end(), e.surface.begin(), e.surface.end());
            stringPool.push_back('\0');
        }
    }
    tokenOffsets.push_back(static_cast<uint32_t>(tokens.size()));

    constexpr uint32_t kPosCount = 8;
    std::vector<int16_t> posMatrix(kPosCount * kPosCount, 100);

    hp_ime::DictHeader dhdr{};
    std::memcpy(dhdr.magic, "MYIMEDIC", 8);
    dhdr.version            = 1;
    dhdr.marisa_size        = static_cast<uint32_t>(marisaBytes.size());
    dhdr.marisa_offset      = 64;
    const uint64_t tokOffPos = hp_ime::align64(dhdr.marisa_offset + dhdr.marisa_size);
    const uint64_t tokOffLen = tokenOffsets.size() * sizeof(uint32_t);
    dhdr.token_table_offset = hp_ime::align64(tokOffPos + tokOffLen);
    dhdr.token_count        = static_cast<uint32_t>(tokens.size());
    dhdr.token_stride       = sizeof(hp_ime::WordToken);
    dhdr.string_pool_offset = hp_ime::align64(dhdr.token_table_offset + tokens.size() * sizeof(hp_ime::WordToken));
    dhdr.string_pool_size   = static_cast<uint32_t>(stringPool.size());
    dhdr.pos_count          = kPosCount;
    dhdr.pos_matrix_offset  = hp_ime::align64(dhdr.string_pool_offset + dhdr.string_pool_size);
    const uint64_t dictSize = hp_ime::align64(dhdr.pos_matrix_offset + posMatrix.size() * sizeof(int16_t));

    std::vector<char> dictBuf(static_cast<size_t>(dictSize), 0);
    std::memcpy(dictBuf.data(), &dhdr, sizeof(dhdr));
    std::memcpy(dictBuf.data() + dhdr.marisa_offset, marisaBytes.data(), marisaBytes.size());
    std::memcpy(dictBuf.data() + tokOffPos, tokenOffsets.data(), tokOffLen);
    std::memcpy(dictBuf.data() + dhdr.token_table_offset, tokens.data(), tokens.size() * sizeof(hp_ime::WordToken));
    std::memcpy(dictBuf.data() + dhdr.string_pool_offset, stringPool.data(), stringPool.size());
    std::memcpy(dictBuf.data() + dhdr.pos_matrix_offset, posMatrix.data(), posMatrix.size() * sizeof(int16_t));

    {
        std::ofstream ofs(dir / "dict.bin", std::ios::binary | std::ios::trunc);
        ofs.write(dictBuf.data(), static_cast<std::streamsize>(dictBuf.size()));
        if (!ofs) return false;
    }

    hp_ime::KenLM4Header lhdr{};
    std::memcpy(lhdr.magic, "MYKENLM4", 8);
    lhdr.version   = 1;
    lhdr.max_order = 4;
    const uint64_t tablesStart = sizeof(hp_ime::KenLM4Header) + sizeof(hp_ime::QuantCodebook);
    for (int i = 0; i < 4; ++i) {
        lhdr.counts[i]  = 0;
        lhdr.offsets[i] = tablesStart;
    }
    hp_ime::QuantCodebook cb{};
    {
        std::ofstream ofs(dir / "kenlm.binary", std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(&lhdr), sizeof(lhdr));
        ofs.write(reinterpret_cast<const char*>(&cb), sizeof(cb));
        if (!ofs) return false;
    }

    constexpr uint32_t kVocab = 16;
    auto align64Sz = [](size_t v) { return (v + 63) & ~size_t(63); };

    hp_ime::RerankerHeader rhdr{};
    std::memcpy(rhdr.magic, "MYGRULM1", 8);
    rhdr.version         = 1;
    rhdr.vocab_size      = kVocab;
    rhdr.embed_dim       = 64;
    rhdr.hidden_dim      = 128;
    rhdr.num_layers      = 2;
    rhdr.char_map_count  = 1;
    rhdr.char_map_offset = 64;
    rhdr.weights_offset  = 128;

    size_t off = rhdr.weights_offset;
    auto advance = [&](size_t len) { off = align64Sz(off + len); };
    advance(kVocab * 64);
    advance(kVocab * sizeof(float));
    advance(384 * 64);
    advance(384 * sizeof(float));
    advance(384 * sizeof(float));
    advance(384 * 128);
    advance(384 * sizeof(float));
    advance(384 * sizeof(float));
    advance(384 * 128);
    advance(384 * sizeof(float));
    advance(384 * sizeof(float));
    advance(384 * 128);
    advance(384 * sizeof(float));
    advance(384 * sizeof(float));
    advance(64 * 128);
    advance(64 * sizeof(float));
    advance(64 * sizeof(float));
    advance(kVocab * sizeof(float));

    std::vector<char> rerankBuf(off, 0);
    std::memcpy(rerankBuf.data(), &rhdr, sizeof(rhdr));
    hp_ime::CharMapEntry cme{0x4ECA, 4, 0};
    std::memcpy(rerankBuf.data() + rhdr.char_map_offset, &cme, sizeof(cme));

    {
        std::ofstream ofs(dir / "reranker.bin", std::ios::binary | std::ios::trunc);
        ofs.write(rerankBuf.data(), static_cast<std::streamsize>(rerankBuf.size()));
        if (!ofs) return false;
    }

    return true;
}

} // namespace mokz_session_test
