#pragma once

#include "mokz/session/session_types.hpp"
#include <algorithm>
#include <exception>
#include <fcitx-utils/log.h>
#include <fcitx/candidatelist.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputpanel.h>
#include <fcitx/userinterface.h>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace mokz::fcitx5_ui {

class SuggestWord : public fcitx::CandidateWord {
public:
    using SelectCallback = std::function<void(fcitx::InputContext*, int)>;

    explicit SuggestWord(fcitx::Text text, int index, SelectCallback onSelect)
        : fcitx::CandidateWord(std::move(text)),
          index_(index),
          onSelect_(std::move(onSelect)) {}

    void select(fcitx::InputContext* ic) const override {
        if (!ic || !onSelect_) return;
        try {
            onSelect_(ic, index_);
        } catch (const std::exception& e) {
            FCITX_ERROR() << "[MokzAddon] Exception caught in SuggestWord::select: " << e.what();
        } catch (...) {
            FCITX_ERROR() << "[MokzAddon] Unknown exception caught in SuggestWord::select.";
        }
    }

private:
    int index_;
    SelectCallback onSelect_;
};

class PreeditRenderer {
public:
    static void setClientOrServerPreedit(fcitx::InputContext* ic, const fcitx::Text& text) {
        if (ic->capabilityFlags().test(fcitx::CapabilityFlag::Preedit)) {
            ic->inputPanel().setClientPreedit(text);
        } else {
            ic->inputPanel().setPreedit(text);
        }
        ic->updatePreedit();
    }

    static void renderSessionOutput(
        fcitx::InputContext* ic,
        const SessionOutput& out,
        SuggestWord::SelectCallback onSelect)
    {
        if (!ic) return;

        if (!out.committedText.empty()) {
            ic->commitString(out.committedText);
        }

        if (!out.hasComposition && out.preeditSegments.empty()) {
            ic->inputPanel().reset();
            ic->updatePreedit();
            ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
            return;
        }

        fcitx::Text text;
        for (const auto& seg : out.preeditSegments) {
            const fcitx::TextFormatFlags flag =
                (seg.style == PreeditStyle::Highlight)
                    ? fcitx::TextFormatFlags{fcitx::TextFormatFlag::HighLight,
                                             fcitx::TextFormatFlag::Underline}
                    : fcitx::TextFormatFlags{fcitx::TextFormatFlag::Underline};
            text.append(seg.text, flag);
        }
        const std::string fullPreedit = text.toString();
        // 全フロントエンド統一:
        // - 状態 β・γ (CONVERT_STAGE2: 候補窓非表示・表示とも):
        //   縦棒キャレットは常にコンポジション全体の末尾（一番右端）へ配置し、選択文節は強調属性で表現する。
        // - 状態 α (INPUTTING) 等: MokzSession が返す preeditCursorByte に同期した縦棒キャレットを配置する。
        if (out.mode == ImeMode::CONVERT_STAGE2) {
            text.setCursor(static_cast<int>(fullPreedit.size()));
        } else {
            std::size_t safeCursorByte = static_cast<std::size_t>(
                std::clamp(out.preeditCursorByte, 0, static_cast<int>(fullPreedit.size())));
            while (safeCursorByte > 0 &&
                   (static_cast<unsigned char>(fullPreedit[safeCursorByte]) & 0xC0u) == 0x80u) {
                --safeCursorByte;
            }
            text.setCursor(static_cast<int>(safeCursorByte));
        }
        setClientOrServerPreedit(ic, text);

        if (!out.candidates.visible || out.candidates.items.empty()) {
            ic->inputPanel().setAuxDown(fcitx::Text());
            ic->inputPanel().setCandidateList(nullptr);
            ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
            return;
        }

        auto candidateList = std::make_unique<fcitx::CommonCandidateList>();
        fcitx::KeyList selectionKeys;
        selectionKeys.emplace_back(FcitxKey_1);
        selectionKeys.emplace_back(FcitxKey_2);
        selectionKeys.emplace_back(FcitxKey_3);
        selectionKeys.emplace_back(FcitxKey_4);
        selectionKeys.emplace_back(FcitxKey_5);
        selectionKeys.emplace_back(FcitxKey_6);
        selectionKeys.emplace_back(FcitxKey_7);
        selectionKeys.emplace_back(FcitxKey_8);
        selectionKeys.emplace_back(FcitxKey_9);
        candidateList->setSelectionKey(selectionKeys);

        const int pageSize  = std::max(1, out.candidates.pageSize);
        const int safeIndex = std::clamp(
            out.candidates.selectedIndex,
            0,
            std::max(0, static_cast<int>(out.candidates.items.size()) - 1));
        candidateList->setPageSize(pageSize);
        candidateList->setLayoutHint(fcitx::CandidateLayoutHint::Vertical);

        for (size_t i = 0; i < out.candidates.items.size(); ++i) {
            candidateList->append<SuggestWord>(
                fcitx::Text(out.candidates.items[i]), static_cast<int>(i), onSelect);
        }

        const int totalPages = candidateList->totalPages();
        int targetPage = 0;
        if (totalPages > 0) {
            targetPage = std::clamp(safeIndex / pageSize, 0, totalPages - 1);
            candidateList->setPage(targetPage);
        }
        candidateList->setGlobalCursorIndex(safeIndex);

        if (totalPages > 1) {
            ic->inputPanel().setAuxDown(fcitx::Text(
                std::to_string(targetPage + 1) + "/" + std::to_string(totalPages)));
        } else {
            ic->inputPanel().setAuxDown(fcitx::Text());
        }
        ic->inputPanel().setCandidateList(std::move(candidateList));
        ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel);
    }
};

} // namespace mokz::fcitx5_ui
