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
#include <type_traits>
#include <utility>
#include <vector>

namespace mokz::tsf {

// 未実行の EditSession がキューに滞留し続けた場合の最大保持深度（マジックナンバー禁止）
inline constexpr std::size_t kMaxEditSessionQueueDepth = 64;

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
    explicit EditSessionQueue(std::size_t maxDepth = kMaxEditSessionQueueDepth) noexcept
        : maxDepth_(maxDepth > 0 ? maxDepth : 1u) {}

    // DoEditSession(ec) 実行中の RAII スコープガード。
    // 通常終了・例外送出のいずれの経路でも finishEditSession() を確実に実行し、
    // inFlight_ の恒久ロック（デッドロック）を構造的に防止する。
    template <typename OnNext>
    class ScopedFinish {
    public:
        ScopedFinish(EditSessionQueue& queue, OnNext onNext) noexcept
            : queue_(&queue), onNext_(std::move(onNext)) {}

        ScopedFinish(const ScopedFinish&) = delete;
        ScopedFinish& operator=(const ScopedFinish&) = delete;

        ~ScopedFinish() noexcept {
            finish();
        }

        void finish() noexcept {
            if (finished_ || queue_ == nullptr) {
                return;
            }
            finished_ = true;
            std::optional<ContextKey> next;
            try {
                next = queue_->finishEditSession();
            } catch (...) {
                queue_->clear();
                return;
            }
            if (next) {
                try {
                    onNext_(std::move(*next));
                } catch (...) {
                    // 後続セッションの発行に失敗した場合は inFlight_ を安全解除する
                    queue_->clear();
                }
            }
        }

    private:
        EditSessionQueue* queue_ = nullptr;
        OnNext            onNext_;
        bool              finished_ = false;
    };

    template <typename OnNext>
    ScopedFinish<std::decay_t<OnNext>> makeFinishGuard(OnNext&& onNext) noexcept {
        return ScopedFinish<std::decay_t<OnNext>>(*this, std::forward<OnNext>(onNext));
    }

    // スナップショット適用要求を FIFO キューへ積む。
    // 戻り値が true の場合のみ、呼び出し側は先頭コンテキストに対して RequestEditSession を発行する。
    // false の場合は先行 EditSession が実行待ち (TF_S_ASYNC) であり、その完了時に順次ドレインされる。
    // キュー深度上限 (maxDepth_) を超える場合は最古のエントリを破棄して最新状態を保持する。
    bool enqueueSnapshot(ContextKey ctx, ipc::SessionSnapshot snap) {
        const bool canCoalesce =
            !queue_.empty() &&
            queue_.back().context == ctx &&
            queue_.back().kind == EditSessionOpKind::ApplySnapshot &&
            queue_.back().snapshot.committedText.empty() &&
            snap.committedText.empty() &&
            !queue_.back().snapshot.undoCommit.active &&
            !snap.undoCommit.active &&
            queue_.back().snapshot.hasComposition &&
            snap.hasComposition;

        if (canCoalesce) {
            queue_.back().seq      = ++nextSeq_;
            queue_.back().snapshot = std::move(snap);
        } else {
            evictOverflowIfNeeded();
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
            ++inFlightToken_;
            return true;
        }
        return false;
    }

    // フェイルセーフ Composition 終了要求を FIFO キューへ積む（常に境界として保持）。
    // キュー深度上限超過時は最古エントリを破棄してフェイルセーフ終了を優先保持する。
    bool enqueueFailSafeEnd(ContextKey ctx) {
        evictOverflowIfNeeded();
        EditSessionOp<ContextKey> op;
        op.seq     = ++nextSeq_;
        op.context = std::move(ctx);
        op.kind    = EditSessionOpKind::FailSafeEndComposition;
        queue_.push_back(std::move(op));

        if (!inFlight_) {
            inFlight_        = true;
            inFlightContext_ = queue_.front().context;
            ++inFlightToken_;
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
            ++inFlightToken_;
            return std::nullopt;
        }
        inFlight_        = true;
        inFlightContext_ = queue_.front().context;
        ++inFlightToken_;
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

    // TF_S_ASYNC 遅延後に ITfContext 破棄等で DoEditSession が一度も呼ばれず
    // CEditSession が破棄された場合に呼ぶ。inFlight_ を安全に解放し、別コンテキストが残っていれば返す。
    std::optional<ContextKey> onEditSessionAborted(const ContextKey& ctx) {
        if (!inFlight_) {
            return std::nullopt;
        }
        while (!queue_.empty() && queue_.front().context == ctx) {
            queue_.pop_front();
        }
        return finishEditSession();
    }

    // 発行時トークン一致時のみ未実行破棄を適用するオーバーロード（Deactivate/再 Activate 後の旧セッション遅延破棄を無視）。
    std::optional<ContextKey> onEditSessionAborted(const ContextKey& ctx,
                                                   std::uint64_t expectedToken) {
        if (!inFlight_ || expectedToken == 0u || expectedToken != inFlightToken_) {
            return std::nullopt;
        }
        return onEditSessionAborted(ctx);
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
        ++inFlightToken_;
    }

    bool inFlight() const noexcept { return inFlight_; }
    bool empty() const noexcept { return queue_.empty(); }
    std::size_t pendingCount() const noexcept { return queue_.size(); }
    std::size_t maxDepth() const noexcept { return maxDepth_; }
    std::size_t droppedCount() const noexcept { return droppedCount_; }
    std::uint64_t inFlightToken() const noexcept { return inFlight_ ? inFlightToken_ : 0u; }

    const std::optional<ContextKey>& inFlightContext() const noexcept {
        return inFlightContext_;
    }

private:
    void evictOverflowIfNeeded() noexcept {
        while (queue_.size() >= maxDepth_) {
            queue_.pop_front();
            ++droppedCount_;
        }
    }

    std::deque<EditSessionOp<ContextKey>> queue_;
    bool                                  inFlight_ = false;
    std::optional<ContextKey>             inFlightContext_;
    std::uint64_t                         nextSeq_       = 0;
    std::uint64_t                         inFlightToken_ = 0;
    std::size_t                           maxDepth_      = kMaxEditSessionQueueDepth;
    std::size_t                           droppedCount_  = 0;
};

// TSF ドキュメントロック（DoEditSession / OnCompositionTerminated）保持中に
// 同期 IPC Cancel を直接送出しないための遅延キャンセル状態管理（OS 非依存純粋 C++20）。
// - ロック保持中（lockDepth_ > 0）は対象 sessionId を記録して遅延する。
// - ロック外（lockDepth_ == 0）で flush 時に現在の sessionId と一致する場合のみ送出を許可する。
// - セッション再作成・切断・Deactivate 時は古い Cancel による新セッション誤爆を防ぐため即破棄する。
class PendingServerCancel {
public:
    class ScopedLockGuard {
    public:
        explicit ScopedLockGuard(PendingServerCancel& state) noexcept : state_(&state) {
            ++state_->lockDepth_;
        }
        ~ScopedLockGuard() noexcept {
            if (state_ != nullptr && state_->lockDepth_ > 0u) {
                --state_->lockDepth_;
            }
        }

        ScopedLockGuard(const ScopedLockGuard&) = delete;
        ScopedLockGuard& operator=(const ScopedLockGuard&) = delete;

    private:
        PendingServerCancel* state_ = nullptr;
    };

    [[nodiscard]] ScopedLockGuard enterDocumentLock() noexcept {
        return ScopedLockGuard(*this);
    }

    bool inDocumentLock() const noexcept { return lockDepth_ > 0u; }
    std::uint32_t lockDepth() const noexcept { return lockDepth_; }
    std::uint64_t pendingSessionId() const noexcept { return pendingSessionId_; }
    bool hasPending() const noexcept { return pendingSessionId_ != 0u; }

    // Cancel 要求を受理する。
    // - ロック保持中なら対象 sessionId を記録して false（遅延）を返す。
    // - ロック外なら記録をクリアし、currentSessionId != 0 のとき true（即時送出可）を返す。
    bool requestCancel(std::uint64_t currentSessionId) noexcept {
        if (currentSessionId == 0u) {
            pendingSessionId_ = 0u;
            return false;
        }
        if (lockDepth_ > 0u) {
            pendingSessionId_ = currentSessionId;
            return false;
        }
        pendingSessionId_ = 0u;
        return true;
    }

    // ロック外で保留中 Cancel を取り出す（ワンショット消費）。
    // - lockDepth_ > 0 の間は保留を維持して 0 を返す。
    // - ロック外で currentSessionId と不一致（または 0）の場合は古い保留を破棄して 0 を返す。
    std::uint64_t takePendingIfMatches(std::uint64_t currentSessionId) noexcept {
        if (lockDepth_ > 0u || pendingSessionId_ == 0u) {
            return 0u;
        }
        const std::uint64_t target = pendingSessionId_;
        pendingSessionId_ = 0u;
        if (currentSessionId == 0u || target != currentSessionId) {
            return 0u;
        }
        return target;
    }

    void clearPending() noexcept {
        pendingSessionId_ = 0u;
    }

    void resetAll() noexcept {
        pendingSessionId_ = 0u;
        lockDepth_        = 0u;
    }

private:
    std::uint32_t lockDepth_        = 0u;
    std::uint64_t pendingSessionId_ = 0u;
};

} // namespace mokz::tsf
