#pragma once

// Windows TSF ウォームアップスレッドプール実行と Deactivate() キャンセルの
// 状態遷移ヘルパー（OS 非依存純粋 C++20）。
//
// tryBegin() と requestCancel() の両方から std::memory_order_seq_cst でアクセスすることで、
// 「スケジュール直後のキャンセル取りこぼし」および「Deactivate() 側の pipeClient_ 同時アクセス」を
// 構造的に防ぐ（Dekker パターンの全順序保証）。

#include <atomic>

namespace mokz::tsf {

struct WarmupLifecycle {
    std::atomic<bool> inFlight{false};
    std::atomic<bool> cancelled{false};

    // ウォームアップ実行権を取得する。
    // 既に実行中またはキャンセル済みの場合は false を返す。
    bool tryBegin() noexcept {
        if (inFlight.exchange(true, std::memory_order_seq_cst)) {
            return false;
        }
        if (cancelled.load(std::memory_order_seq_cst)) {
            inFlight.store(false, std::memory_order_seq_cst);
            return false;
        }
        return true;
    }

    // ウォームアップ実行完了時に必ず呼び出す。
    void end() noexcept {
        inFlight.store(false, std::memory_order_seq_cst);
    }

    // キャンセルを要求し、呼び出し時点でワーカースレッドが実行中かどうかを返す。
    // true を返した場合、呼び出し側は共有 PipeClient へ触れずワーカー側での後処理に委ねる。
    bool requestCancel() noexcept {
        cancelled.store(true, std::memory_order_seq_cst);
        return inFlight.load(std::memory_order_seq_cst);
    }

    bool isCancelled() const noexcept {
        return cancelled.load(std::memory_order_acquire);
    }

    bool isInFlight() const noexcept {
        return inFlight.load(std::memory_order_acquire);
    }
};

} // namespace mokz::tsf
