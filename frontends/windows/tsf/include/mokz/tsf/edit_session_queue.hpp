#pragma once

// Windows TSF 非同期 EditSession (TF_ES_ASYNCDONTCARE | TF_ES_READWRITE) の
// 厳密 FIFO 直列化キュー（OS 非依存純粋 C++20）。
//
// 背景:
// TSF の RequestEditSession(TF_ES_ASYNCDONTCARE) は、先行セッションがドキュメントロック待ちで
// TF_S_ASYNC キューに入った直後にロックが解放されると、後続の RequestEditSession が同期実行され
// 先行セッションを追い越す（順序逆転）現象が起きる。
// 変換確定直後の高速打鍵で「おそらくだ」確定と後続「kyodou」が追い越し合うと、
// 確定・EndComposition・新規 StartComposition・SetText が破綻し「おそらくだgakよどう」等の
// 文字順逆転・未確定混入を引き起こす。
//
// 対策:
// - 同時に TSF へ発行する EditSession は常に最大 1 件（inFlight_）に制限する。
// - inFlight_ 中に到着したスナップショットは新規 RequestEditSession を発行せず FIFO キューへ積む。
// - 同一コンテキストの連続する「確定なし・未確定更新のみ」スナップショットのみ末尾上書きで
//   コアレスし、確定テキストあり（committedText 非空）・コンポジション終了（hasComposition == false）・
//   FailSafeEndComposition 境界は絶対にコアレスせず厳密 FIFO 順で適用する。

#include "mokz/ipc/messages.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <utility>
#include <vector>

namespace mokz::tsf {

enum class EditSessionOpKind : std::uint8_t {
    ApplySnapshot = 0,
    FailSafeEndComposition,
};

template <typename ContextKey>
struct EditSessionOp {
    std::uint64_t        seq      = 0;
    ContextKey           context{};
    EditSessionOpKind    kind     = EditSessionOpKind::ApplySnapshot;
    ipc::SessionSnapshot snapshot{};
};

template <typename ContextKey>
class EditSessionQueue {
public:
    // スナップショット適用要求を FIFO キューへ積む。
    // 戻り値が true の場合のみ、呼び出し側は先頭コンテキストに対して RequestEditSession を発行する。
    // false の場合は先行 EditSession が実行待ち (TF_S_ASYNC) であり、その完了時に順次ドレインされる。
    bool enqueueSnapshot(ContextKey ctx, ipc::SessionSnapshot snap) {
        const bool canCoalesce =
            !queue_.empty() &&
            queue_.back().context == ctx &&
            queue_.back().kind == EditSessionOpKind::ApplySnapshot &&
            queue_.back().snapshot.committedText.empty() &&
            snap.committedText.empty() &&
            queue_.back().snapshot.hasComposition &&
            snap.hasComposition;

        if (canCoalesce) {
            queue_.back().seq      = ++nextSeq_;
            queue_.back().snapshot = std::move(snap);
        } else {
            EditSessionOp<ContextKey> op;
            op.seq      = ++nextSeq_;
            op.context  = std::move(ctx);
            op.kind     = EditSessionOpKind::ApplySnapshot;
            op.snapshot = std::move(snap);
            queue_.push_back(std::move(op));
        }

        if (!inFlight_) {
            inFlight_        = true;
            inFlightContext_ = queue_.front().context;
            return true;
        }
        return false;
    }

    // フェイルセーフ Composition 終了要求を FIFO キューへ積む（常に境界として保持）。
    bool enqueueFailSafeEnd(ContextKey ctx) {
        EditSessionOp<ContextKey> op;
        op.seq     = ++nextSeq_;
        op.context = std::move(ctx);
        op.kind    = EditSessionOpKind::FailSafeEndComposition;
        queue_.push_back(std::move(op));

        if (!inFlight_) {
            inFlight_        = true;
            inFlightContext_ = queue_.front().context;
            return true;
        }
        return false;
    }

    // DoEditSession(ec) 内で、指定コンテキストに対する先頭の連続操作を厳密 FIFO 順で取り出す。
    std::vector<EditSessionOp<ContextKey>> drainForContext(const ContextKey& ctx) {
        std::vector<EditSessionOp<ContextKey>> batch;
        while (!queue_.empty() && queue_.front().context == ctx) {
            batch.push_back(std::move(queue_.front()));
            queue_.pop_front();
        }
        return batch;
    }

    // DoEditSession(ec) 終了時に呼ぶ。
    // 後続コンテキスト（または再入で追加された操作）が残っていれば、そのコンテキストを返す。
    std::optional<ContextKey> finishEditSession() {
        if (queue_.empty()) {
            inFlight_ = false;
            inFlightContext_.reset();
            return std::nullopt;
        }
        inFlight_        = true;
        inFlightContext_ = queue_.front().context;
        return inFlightContext_;
    }

    // RequestEditSession 自体が失敗（DoEditSession 未呼出）だった場合に呼ぶ。
    // 失敗したコンテキストの先頭連続操作を破棄し、別コンテキストの残操作があればそれを返す。
    std::optional<ContextKey> onRequestFailed(const ContextKey& ctx) {
        while (!queue_.empty() && queue_.front().context == ctx) {
            queue_.pop_front();
        }
        return finishEditSession();
    }

    // 外部 Composition 強制終了時に、同一コンテキストの未適用スナップショットを破棄する。
    void cancelPendingSnapshotsForContext(const ContextKey& ctx) {
        std::deque<EditSessionOp<ContextKey>> remaining;
        for (auto& op : queue_) {
            if (op.context == ctx && op.kind == EditSessionOpKind::ApplySnapshot) {
                continue;
            }
            remaining.push_back(std::move(op));
        }
        queue_ = std::move(remaining);
    }

    void clear() noexcept {
        queue_.clear();
        inFlight_ = false;
        inFlightContext_.reset();
    }

    bool inFlight() const noexcept { return inFlight_; }
    bool empty() const noexcept { return queue_.empty(); }
    std::size_t pendingCount() const noexcept { return queue_.size(); }

    const std::optional<ContextKey>& inFlightContext() const noexcept {
        return inFlightContext_;
    }

private:
    std::deque<EditSessionOp<ContextKey>> queue_;
    bool                                  inFlight_ = false;
    std::optional<ContextKey>             inFlightContext_;
    std::uint64_t                         nextSeq_ = 0;
};

} // namespace mokz::tsf
