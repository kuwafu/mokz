#!/usr/bin/env python3
"""
Stage 6 Reranker Trainer:
  Module A: Bidirectional char-level 1D-CNN (PyTorch, INT8 per-row quantized, <= 800 KB)
  Module B: Vectorized NumPy Histogram LambdaMART GBDT (64-200 trees, depth 4-5)
  Export  : Single zero-copy mmap binary dict_tools/reranker_v2.bin (<= 1.5 MB)
"""

import collections
import math
import os
import struct
import time
import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CACHE_DIR = os.path.join(ROOT, "dict_tools", "cache")
OUT_BIN = os.path.join(ROOT, "dict_tools", "reranker_v2.bin")

# Must match third_party/hp-ime/include/stage1_features.hpp & reranker_v2_format.hpp
K_STAGE1_DIM = 46
K_LEFT_CTX_DIM = 8
K_CNN_OUT_DIM = 5
K_GBDT_DIM = 69
K_MAX_LEFT_CTX_CHARS = 16
K_MAX_CAND_CHARS = 64
K_MAX_SEQ_LEN = 81
TOK_PAD = 0
TOK_UNK = 1
TOK_SEP = 2

FEATURE_NAMES = [
    # 0..45: Stage 1 white-box features
    "s1_total_cost", "s1_cost_diff_best", "s1_cost_zscore", "s1_rank",
    "s1_word_cost_sum", "s1_word_cost_max", "s1_word_cost_mean",
    "s1_pos_cost_sum", "s1_pos_cost_max", "s1_pos_cost_mean", "s1_eos_pos_cost",
    "s1_lm_cost_sum", "s1_lm_lp_mean", "s1_lm_lp_min",
    "s1_num_segments", "s1_num_chars", "s1_yomi_chars", "s1_avg_seg_len",
    "s1_oov_count", "s1_short_pen_count",
    "s1_lm_4g_cnt", "s1_lm_3g_cnt", "s1_lm_2g_cnt", "s1_lm_1g_cnt", "s1_lm_unk_cnt",
    "s1_lm_4g_rate", "s1_lm_3g_rate", "s1_lm_2g_rate", "s1_lm_1g_rate", "s1_lm_unk_rate",
    "s1_min_lm_order",
    "s1_en_node_cnt", "s1_en_tier1_cnt", "s1_en_tier2_cnt", "s1_bio_oov_cnt",
    "s1_script_switches", "s1_covers_broken", "s1_input_broken", "s1_full_span_en",
    "s1_en_char_ratio", "s1_kanji_ratio", "s1_hira_ratio", "s1_kata_ratio", "s1_ascii_ratio",
    "s1_hist_decay", "s1_hist_commit",
    # 46..53: Left context features
    "lc_has_ctx", "lc_last_script", "lc_ascii_ratio32", "lc_kanji_ratio32",
    "lc_has_tech_sym", "lc_has_en_dict", "lc_ends_space", "lc_len_norm",
    # 54..61: CNN features
    "cnn_logit", "cnn_logit_diff_best", "cnn_logit_zscore", "cnn_prob",
    "cnn_emb0", "cnn_emb1", "cnn_emb2", "cnn_emb3",
    # 62..68: Group-relative & interaction features
    "cost_ratio_best", "seg_diff_min", "lm_lp_diff_max",
    "en_x_lc_ascii", "en_x_lc_en_dict", "en_x_lc_kanji", "kanji_x_lc_kanji",
]
assert len(FEATURE_NAMES) == K_GBDT_DIM


def align64(n: int) -> int:
    return (n + 63) & ~63


def char_lcs_f1(pred: str, gold: str) -> float:
    if pred == gold:
        return 1.0
    if not pred or not gold:
        return 0.0
    n, m = len(pred), len(gold)
    dp = [0] * (m + 1)
    for c in pred:
        prev = 0
        for j, g in enumerate(gold, 1):
            cur = dp[j]
            if c == g:
                dp[j] = prev + 1
            elif dp[j - 1] > dp[j]:
                dp[j] = dp[j - 1]
            prev = cur
    return (2.0 * dp[m]) / (n + m)


def load_dataset(path: str):
    """Load TSV collected by collect_stage1_candidates."""
    groups = []
    cur_qid = None
    cur_rows = []

    def flush():
        if not cur_rows:
            return
        gold = cur_rows[0]["gold"]
        for r in cur_rows:
            f1 = char_lcs_f1(r["cand"], gold)
            r["exact"] = 1 if r["cand"] == gold else 0
            r["f1"] = f1
            if r["exact"]:
                r["rel"] = 3.0
            elif f1 >= 0.85:
                r["rel"] = 2.0
            elif f1 >= 0.65:
                r["rel"] = 1.0
            else:
                r["rel"] = 0.0
        groups.append(cur_rows)

    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            p = line.rstrip("\n").split("\t")
            if len(p) < 8 + K_STAGE1_DIM + K_LEFT_CTX_DIM:
                continue
            qid = p[0]
            if qid != cur_qid:
                flush()
                cur_qid = qid
                cur_rows = []
            s1 = np.array([float(x) for x in p[8 : 8 + K_STAGE1_DIM]], dtype=np.float32)
            lc = np.array([float(x) for x in p[8 + K_STAGE1_DIM : 8 + K_STAGE1_DIM + K_LEFT_CTX_DIM]], dtype=np.float32)
            cur_rows.append({
                "qid": qid,
                "cat": p[2],
                "yomi": p[3],
                "left_ctx": p[4],
                "gold": p[5],
                "cand": p[6],
                "gru": float(p[7]),
                "s1": s1,
                "lc": lc,
            })
        flush()
    return groups


def build_vocab(train_groups, max_vocab: int = 4096):
    counts = collections.Counter()
    for g in train_groups:
        for r in g:
            for ch in r["cand"][:K_MAX_CAND_CHARS]:
                counts[ord(ch)] += 1
            for ch in r["left_ctx"][-K_MAX_LEFT_CTX_CHARS:]:
                counts[ord(ch)] += 1
    # Always include printable ASCII, Hiragana, Katakana
    must_cps = list(range(0x20, 0x7F)) + list(range(0x3041, 0x3097)) + list(range(0x30A1, 0x30FD))
    cp_to_id = {}
    next_id = 3
    for cp in must_cps:
        if cp not in cp_to_id and next_id < max_vocab:
            cp_to_id[cp] = next_id
            next_id += 1
    for cp, cnt in counts.most_common():
        if cnt < 2:
            break
        if cp not in cp_to_id and next_id < max_vocab:
            cp_to_id[cp] = next_id
            next_id += 1
    return cp_to_id, next_id


def encode_sequence(left_ctx: str, cand: str, cp_to_id: dict):
    lc_tail = left_ctx[-K_MAX_LEFT_CTX_CHARS:] if left_ctx else ""
    c_head = cand[:K_MAX_CAND_CHARS]
    ids = [cp_to_id.get(ord(ch), TOK_UNK) for ch in lc_tail]
    ids.append(TOK_SEP)
    cand_start = len(ids)
    ids.extend(cp_to_id.get(ord(ch), TOK_UNK) for ch in c_head)
    cand_end = len(ids)
    return ids, cand_start, cand_end


class BiCnnSurfaceEncoder(nn.Module):
    def __init__(self, vocab_size: int, emb_dim=32, c1a=16, c1b=16, c2=32, fc1=16, out_dim=5):
        super().__init__()
        self.vocab_size = vocab_size
        self.emb_dim = emb_dim
        self.c1a_out = c1a
        self.c1b_out = c1b
        self.c2_out = c2
        self.fc1_out = fc1
        self.out_dim = out_dim

        self.emb = nn.Embedding(vocab_size, emb_dim, padding_idx=TOK_PAD)
        self.conv1a = nn.Conv1d(emb_dim, c1a, kernel_size=3, padding=1)
        self.conv1b = nn.Conv1d(emb_dim, c1b, kernel_size=5, padding=2)
        self.conv2 = nn.Conv1d(c1a + c1b, c2, kernel_size=3, padding=1)
        self.fc1 = nn.Linear(2 * c2, fc1)
        self.fc2 = nn.Linear(fc1, out_dim)
        self.drop = nn.Dropout(0.20)
        # Auxiliary training-only head to shape cnn_embed[0..3]
        self.aux_head = nn.Linear(out_dim - 1, 2)

    def forward(self, ids, cand_mask):
        # ids: [B, T], cand_mask: [B, T] (1.0 on candidate span, 0.0 elsewhere)
        seq_mask = (ids != TOK_PAD).float().unsqueeze(1)  # [B, 1, T]
        x = self.emb(ids).transpose(1, 2) * seq_mask      # [B, E, T]
        h1a = self.conv1a(x)
        h1b = self.conv1b(x)
        h1 = F.relu(torch.cat([h1a, h1b], dim=1)) * seq_mask
        h1 = self.drop(h1)
        h2 = F.relu(self.conv2(h1) + h1) * seq_mask       # [B, C2, T]

        cm = cand_mask.unsqueeze(1)                       # [B, 1, T]
        denom = cm.sum(dim=2).clamp(min=1.0)              # [B, 1]
        avg_p = (h2 * cm).sum(dim=2) / denom              # [B, C2]
        neg_inf = (1.0 - cm) * (-1e4)
        max_p = (h2 + neg_inf).max(dim=2).values          # [B, C2]
        pooled = torch.cat([avg_p, max_p], dim=1)         # [B, 2*C2]
        h_fc = F.relu(self.fc1(self.drop(pooled)))        # [B, FC1]
        out = self.fc2(h_fc)                              # [B, 5]
        return out


def quantize_per_row_int8(arr: np.ndarray):
    """Per-row symmetric INT8 quantization matching C++ dequant."""
    orig_shape = arr.shape
    mat = arr.reshape(orig_shape[0], -1).astype(np.float32)
    max_abs = np.max(np.abs(mat), axis=1)
    scales = np.where(max_abs > 1e-8, max_abs / 127.0, 1.0).astype(np.float32)
    q = np.clip(np.round(mat / scales[:, None]), -127, 127).astype(np.int8)
    return q.reshape(orig_shape), scales


def dequantize_model_in_place(model: BiCnnSurfaceEncoder):
    """Apply exact INT8 round-trip to weights so Python CNN eval matches C++ INT8 inference."""
    with torch.no_grad():
        for tensor in [
            model.emb.weight,
            model.conv1a.weight,
            model.conv1b.weight,
            model.conv2.weight,
            model.fc1.weight,
        ]:
            arr = tensor.detach().cpu().numpy()
            q, s = quantize_per_row_int8(arr)
            if arr.ndim == 2:
                dq = q.astype(np.float32) * s[:, None]
            else:
                dq = q.astype(np.float32) * s[:, None, None]
            if tensor is model.emb.weight:
                dq[0, :] = 0.0
            tensor.copy_(torch.from_numpy(dq))


def pack_groups_to_tensors(groups, cp_to_id: dict):
    """Pack groups into flat padded arrays for fast batched PyTorch training/inference."""
    all_ids = []
    all_cm = []
    all_rel = []
    all_f1 = []
    all_exact = []
    group_slices = []
    max_len = 1

    for g in groups:
        s = len(all_ids)
        for r in g:
            ids, cs, ce = encode_sequence(r["left_ctx"], r["cand"], cp_to_id)
            if len(ids) > max_len:
                max_len = len(ids)
            all_ids.append(ids)
            all_cm.append((cs, ce))
            all_rel.append(r["rel"])
            all_f1.append(r["f1"])
            all_exact.append(r["exact"])
        group_slices.append((s, len(all_ids)))

    n = len(all_ids)
    ids_arr = np.zeros((n, max_len), dtype=np.int64)
    cm_arr = np.zeros((n, max_len), dtype=np.float32)
    for i, (ids, (cs, ce)) in enumerate(zip(all_ids, all_cm)):
        ids_arr[i, : len(ids)] = ids
        if ce > cs:
            cm_arr[i, cs:ce] = 1.0
        else:
            cm_arr[i, max(0, cs - 1)] = 1.0

    return {
        "ids": ids_arr,
        "cm": cm_arr,
        "rel": np.array(all_rel, dtype=np.float32),
        "f1": np.array(all_f1, dtype=np.float32),
        "exact": np.array(all_exact, dtype=np.float32),
        "slices": group_slices,
    }


def eval_cnn_outputs(model: BiCnnSurfaceEncoder, packed: dict, batch_size: int = 1024) -> np.ndarray:
    model.eval()
    n = packed["ids"].shape[0]
    out = np.zeros((n, K_CNN_OUT_DIM), dtype=np.float32)
    with torch.no_grad():
        for i in range(0, n, batch_size):
            ids_t = torch.from_numpy(packed["ids"][i : i + batch_size])
            cm_t = torch.from_numpy(packed["cm"][i : i + batch_size])
            out[i : i + batch_size] = model(ids_t, cm_t).numpy()
    return out


def train_cnn_model(train_groups, val_groups, cp_to_id: dict, vocab_size: int, epochs: int = 14, seed: int = 42):
    torch.manual_seed(seed)
    np.random.seed(seed)
    torch.set_num_threads(min(8, os.cpu_count() or 4))

    tr_pack = pack_groups_to_tensors(train_groups, cp_to_id)
    va_pack = pack_groups_to_tensors(val_groups, cp_to_id)

    # Filter to trainable multi-candidate groups with non-constant relevance
    trainable_gidxs = []
    for gi, (s, e) in enumerate(tr_pack["slices"]):
        if e - s >= 2:
            rels = tr_pack["rel"][s:e]
            if rels.max() > rels.min():
                trainable_gidxs.append(gi)

    model = BiCnnSurfaceEncoder(vocab_size=vocab_size)
    opt = torch.optim.AdamW(model.parameters(), lr=2.5e-3, weight_decay=2e-3)
    sched = torch.optim.lr_scheduler.CosineAnnealingLR(opt, T_max=epochs)

    rng = np.random.RandomState(seed)
    best_val_em = -1.0
    best_state = None
    batch_groups = 128

    for ep in range(1, epochs + 1):
        model.train()
        order = np.array(trainable_gidxs)
        rng.shuffle(order)
        total_loss = 0.0
        steps = 0

        for bi in range(0, len(order), batch_groups):
            b_g = order[bi : bi + batch_groups]
            row_idxs = []
            local_slices = []
            for gi in b_g:
                s, e = tr_pack["slices"][gi]
                ls = len(row_idxs)
                row_idxs.extend(range(s, e))
                local_slices.append((ls, len(row_idxs)))

            ids_t = torch.from_numpy(tr_pack["ids"][row_idxs])
            cm_t = torch.from_numpy(tr_pack["cm"][row_idxs])
            rel_t = torch.from_numpy(tr_pack["rel"][row_idxs])
            f1_t = torch.from_numpy(tr_pack["f1"][row_idxs])
            ex_t = torch.from_numpy(tr_pack["exact"][row_idxs])

            out = model(ids_t, cm_t)
            logits = out[:, 0]
            emb4 = out[:, 1:]

            # Listwise Softmax Cross-Entropy with graded relevance target distribution
            list_loss = 0.0
            for ls, le in local_slices:
                gl = logits[ls:le]
                gr = rel_t[ls:le]
                target_p = F.softmax(gr * 2.0, dim=0)
                log_p = F.log_softmax(gl, dim=0)
                list_loss = list_loss - (target_p * log_p).sum()
            list_loss = list_loss / len(local_slices)

            # Auxiliary multi-task supervision for cnn_embed[0..3]
            aux = model.aux_head(emb4)
            aux_loss = F.binary_cross_entropy_with_logits(aux[:, 0], ex_t) + F.mse_loss(torch.sigmoid(aux[:, 1]), f1_t)

            loss = list_loss + 0.15 * aux_loss
            opt.zero_grad()
            loss.backward()
            torch.nn.utils.clip_grad_norm_(model.parameters(), 2.0)
            opt.step()
            with torch.no_grad():
                model.emb.weight[0].zero_()
            total_loss += float(loss.item())
            steps += 1
        sched.step()

        # Evaluate on val
        val_out = eval_cnn_outputs(model, va_pack)
        val_em = 0
        for gi, (s, e) in enumerate(va_pack["slices"]):
            pred_i = s + int(np.argmax(val_out[s:e, 0]))
            val_em += int(va_pack["exact"][pred_i] > 0.5)
        val_em_rate = val_em / max(1, len(va_pack["slices"]))
        if val_em_rate > best_val_em:
            best_val_em = val_em_rate
            best_state = {k: v.detach().cpu().clone() for k, v in model.state_dict().items()}
        if ep in (1, 5, 10, epochs):
            print(f"  [CNN ep {ep:2d}/{epochs}] loss={total_loss/max(1,steps):.4f} val_cnn_only_EM={val_em_rate*100:.2f}%")

    model.load_state_dict(best_state)
    dequantize_model_in_place(model)
    return model, best_val_em


def build_gbdt_features(groups, cnn_out: np.ndarray):
    """Build exact 69-dim feature matrix matching C++ RerankerV2Engine::buildFeatureMatrix."""
    n_rows = sum(len(g) for g in groups)
    X = np.zeros((n_rows, K_GBDT_DIM), dtype=np.float32)
    y_rel = np.zeros(n_rows, dtype=np.float32)
    y_exact = np.zeros(n_rows, dtype=np.int32)
    y_f1 = np.zeros(n_rows, dtype=np.float32)
    slices = []

    row = 0
    for g in groups:
        m = len(g)
        s = row
        e = row + m
        slices.append((s, e))

        # CNN group stats
        logits = cnn_out[s:e, 0]
        max_l = float(np.max(logits))
        mean_l = float(np.mean(logits))
        std_l = float(np.std(logits))
        exp_l = np.exp(np.clip(logits - max_l, -20.0, 0.0))
        probs = exp_l / (float(np.sum(exp_l)) + 1e-8)

        # Stage 1 group mins/maxs
        best_cost = min(float(r["s1"][0]) for r in g)
        min_seg = min(float(r["s1"][14]) for r in g)
        max_lm_lp = max(float(r["s1"][12]) for r in g)

        for i, r in enumerate(g):
            idx = s + i
            s1 = r["s1"]
            lc = r["lc"]
            X[idx, 0:K_STAGE1_DIM] = s1
            X[idx, K_STAGE1_DIM : K_STAGE1_DIM + K_LEFT_CTX_DIM] = lc

            c_base = K_STAGE1_DIM + K_LEFT_CTX_DIM
            X[idx, c_base + 0] = logits[i]
            X[idx, c_base + 1] = logits[i] - max_l
            X[idx, c_base + 2] = (logits[i] - mean_l) / (std_l + 1e-3)
            X[idx, c_base + 3] = probs[i]
            X[idx, c_base + 4] = cnn_out[idx, 1]
            X[idx, c_base + 5] = cnn_out[idx, 2]
            X[idx, c_base + 6] = cnn_out[idx, 3]
            X[idx, c_base + 7] = cnn_out[idx, 4]

            i_base = c_base + 8
            has_en = 1.0 if s1[31] > 0.5 else 0.0
            X[idx, i_base + 0] = (float(s1[0]) - best_cost) / (abs(best_cost) + 1000.0)
            X[idx, i_base + 1] = float(s1[14]) - min_seg
            X[idx, i_base + 2] = float(s1[12]) - max_lm_lp
            X[idx, i_base + 3] = has_en * float(lc[2])   # en * lc_ascii_ratio
            X[idx, i_base + 4] = has_en * float(lc[5])   # en * lc_has_en_dict
            X[idx, i_base + 5] = has_en * float(lc[3])   # en * lc_kanji_ratio
            X[idx, i_base + 6] = float(s1[40]) * float(lc[3])  # kanji_ratio * lc_kanji_ratio

            # Continuous relevance blending exact match and F1
            y_rel[idx] = 3.0 if r["exact"] else (2.0 * (r["f1"] ** 2))
            y_exact[idx] = r["exact"]
            y_f1[idx] = r["f1"]

        row = e
    return X, y_rel, y_exact, y_f1, slices


class HistogramLambdaMART:
    """Pure NumPy vectorized Histogram LambdaMART (NDCG ranking GBDT)."""

    def __init__(
        self,
        num_trees=180,
        max_depth=4,
        lr=0.06,
        l2_reg=8.0,
        min_child_hess=2.0,
        min_samples_leaf=20,
        min_split_gain=0.02,
        colsample=0.75,
        subsample=0.85,
        max_bins=64,
        seed=42,
    ):
        self.num_trees = num_trees
        self.max_depth = max_depth
        self.lr = lr
        self.l2_reg = l2_reg
        self.min_child_hess = min_child_hess
        self.min_samples_leaf = min_samples_leaf
        self.min_split_gain = min_split_gain
        self.colsample = colsample
        self.subsample = subsample
        self.max_bins = max_bins
        self.rng = np.random.RandomState(seed)
        self.trees = []
        self.base_score = 0.0
        self.feat_gain = np.zeros(K_GBDT_DIM, dtype=np.float64)
        self.feat_splits = np.zeros(K_GBDT_DIM, dtype=np.int64)

    def _compute_lambdamart_gh(self, scores: np.ndarray, y_rel: np.ndarray, groups_by_size: dict, active_mask: np.ndarray):
        g = np.zeros_like(scores, dtype=np.float64)
        h = np.zeros_like(scores, dtype=np.float64)

        for k, idxs_2d in groups_by_size.items():
            # idxs_2d: [M, k]
            m_mask = active_mask[idxs_2d[:, 0]]
            if not np.any(m_mask):
                continue
            mat_idx = idxs_2d[m_mask]                  # [M_act, k]
            S = scores[mat_idx]                        # [M_act, k]
            R = y_rel[mat_idx]                         # [M_act, k]
            G = np.power(2.0, R) - 1.0                 # [M_act, k]

            # Ideal DCG
            G_sorted = np.sort(G, axis=1)[:, ::-1]
            disc = 1.0 / np.log2(np.arange(k, dtype=np.float64) + 2.0)  # [k]
            idcg = np.sum(G_sorted * disc[None, :], axis=1)             # [M_act]
            valid = idcg > 1e-12
            if not np.any(valid):
                continue
            mat_idx = mat_idx[valid]
            S = S[valid]
            R = R[valid]
            G = G[valid]
            idcg = idcg[valid]

            # Current rank of each item
            order = np.argsort(-S, axis=1)
            ranks = np.empty_like(order)
            rows_ar = np.arange(order.shape[0])[:, None]
            ranks[rows_ar, order] = np.arange(k)[None, :]
            D_cur = disc[ranks]  # [M_act, k]

            # Pairwise tensors [M_act, k, k]
            pair_mask = R[:, :, None] > R[:, None, :]
            delta_ndcg = np.abs((G[:, :, None] - G[:, None, :]) * (D_cur[:, :, None] - D_cur[:, None, :])) / idcg[:, None, None]
            # Add tiny pairwise rank tie-break so rank-1 swaps always get smooth gradient even on equal discounts
            delta_ndcg = np.where(pair_mask, delta_ndcg + 0.05 * np.abs(R[:, :, None] - R[:, None, :]), 0.0)

            diff = np.clip(S[:, :, None] - S[:, None, :], -15.0, 15.0)
            rho = 1.0 / (1.0 + np.exp(diff))
            lam = -delta_ndcg * rho
            hess = delta_ndcg * rho * (1.0 - rho)

            # Accumulate per item
            g_mat = np.sum(lam, axis=2) - np.sum(lam, axis=1)
            h_mat = np.sum(hess, axis=2) + np.sum(hess, axis=1)

            g[mat_idx] += g_mat
            h[mat_idx] += h_mat

        return g, h

    def _fit_tree(self, X_binned: np.ndarray, bin_edges: list, g: np.ndarray, h: np.ndarray, root_rows: np.ndarray):
        n_feats = X_binned.shape[1]
        n_col = max(1, int(round(n_feats * self.colsample)))
        feat_subset = self.rng.choice(n_feats, size=n_col, replace=False)

        nodes = []

        def build(rows: np.ndarray, depth: int) -> int:
            node_id = len(nodes)
            G_sum = float(np.sum(g[rows]))
            H_sum = float(np.sum(h[rows]))
            leaf_val = -G_sum / (H_sum + self.l2_reg)
            leaf_val = float(np.clip(leaf_val, -3.0, 3.0))

            if depth >= self.max_depth or len(rows) < 2 * self.min_samples_leaf or H_sum < 2 * self.min_child_hess:
                nodes.append({"is_leaf": 1, "feature": 0, "threshold": leaf_val, "left": -1, "right": -1})
                return node_id

            parent_score = (G_sum * G_sum) / (H_sum + self.l2_reg)
            best_gain = self.min_split_gain
            best_feat = -1
            best_bin = -1

            g_r = g[rows]
            h_r = h[rows]

            for f in feat_subset:
                edges = bin_edges[f]
                nb = len(edges) + 1
                if nb <= 1:
                    continue
                xb = X_binned[rows, f]
                g_hist = np.bincount(xb, weights=g_r, minlength=nb)
                h_hist = np.bincount(xb, weights=h_r, minlength=nb)
                c_hist = np.bincount(xb, minlength=nb)

                G_L = np.cumsum(g_hist[:-1])
                H_L = np.cumsum(h_hist[:-1])
                C_L = np.cumsum(c_hist[:-1])
                G_R = G_sum - G_L
                H_R = H_sum - H_L
                C_R = len(rows) - C_L

                valid = (
                    (C_L >= self.min_samples_leaf)
                    & (C_R >= self.min_samples_leaf)
                    & (H_L >= self.min_child_hess)
                    & (H_R >= self.min_child_hess)
                )
                if not np.any(valid):
                    continue
                gains = 0.5 * (
                    (G_L * G_L) / (H_L + self.l2_reg)
                    + (G_R * G_R) / (H_R + self.l2_reg)
                    - parent_score
                )
                gains = np.where(valid, gains, -1.0)
                bi = int(np.argmax(gains))
                if gains[bi] > best_gain:
                    best_gain = float(gains[bi])
                    best_feat = int(f)
                    best_bin = bi

            if best_feat < 0:
                nodes.append({"is_leaf": 1, "feature": 0, "threshold": leaf_val, "left": -1, "right": -1})
                return node_id

            thr = float(bin_edges[best_feat][best_bin])
            self.feat_gain[best_feat] += best_gain
            self.feat_splits[best_feat] += 1

            go_left = X_binned[rows, best_feat] <= best_bin
            nodes.append({"is_leaf": 0, "feature": best_feat, "threshold": thr, "left": -1, "right": -1})
            left_id = build(rows[go_left], depth + 1)
            right_id = build(rows[~go_left], depth + 1)
            nodes[node_id]["left"] = left_id
            nodes[node_id]["right"] = right_id
            return node_id

        build(root_rows, 0)
        return nodes

    @staticmethod
    def predict_tree(tree, X: np.ndarray) -> np.ndarray:
        out = np.zeros(X.shape[0], dtype=np.float64)
        # Iterative vectorized traversal
        stack = [(0, np.arange(X.shape[0]))]
        while stack:
            nid, rows = stack.pop()
            if len(rows) == 0:
                continue
            nd = tree[nid]
            if nd["is_leaf"]:
                out[rows] = nd["threshold"]
            else:
                mask = X[rows, nd["feature"]] <= nd["threshold"]
                stack.append((nd["left"], rows[mask]))
                stack.append((nd["right"], rows[~mask]))
        return out

    def predict(self, X: np.ndarray, num_trees: int = 0) -> np.ndarray:
        n = num_trees if num_trees > 0 else len(self.trees)
        pred = np.full(X.shape[0], self.base_score, dtype=np.float64)
        for t in self.trees[:n]:
            pred += self.predict_tree(t, X)
        return pred

    def fit(self, X_tr, y_rel_tr, slices_tr, X_va, y_exact_va, y_f1_va, slices_va):
        # Pre-bin features
        n_rows, n_feats = X_tr.shape
        bin_edges = []
        X_binned = np.zeros((n_rows, n_feats), dtype=np.int32)
        qs = np.linspace(0.02, 0.98, self.max_bins - 1)
        for f in range(n_feats):
            col = X_tr[:, f]
            uniq = np.unique(col)
            if len(uniq) <= 1:
                edges = np.array([], dtype=np.float32)
            elif len(uniq) <= self.max_bins:
                edges = (0.5 * (uniq[:-1] + uniq[1:])).astype(np.float32)
            else:
                edges = np.unique(np.quantile(col, qs)).astype(np.float32)
            bin_edges.append(edges)
            if len(edges) > 0:
                X_binned[:, f] = np.searchsorted(edges, col, side="left")

        # Group queries by size for vectorized LambdaMART
        groups_by_size = collections.defaultdict(list)
        trainable_rows = []
        for s, e in slices_tr:
            k = e - s
            if k >= 2 and y_rel_tr[s:e].max() > y_rel_tr[s:e].min():
                groups_by_size[k].append(np.arange(s, e, dtype=np.int32))
                trainable_rows.extend(range(s, e))
        groups_by_size = {k: np.stack(v, axis=0) for k, v in groups_by_size.items()}
        trainable_rows = np.array(trainable_rows, dtype=np.int32)

        scores_tr = np.zeros(n_rows, dtype=np.float64)
        scores_va = np.zeros(X_va.shape[0], dtype=np.float64)

        best_va_metric = -1.0
        best_n_trees = 1
        no_improve = 0

        for t in range(1, self.num_trees + 1):
            # Subsample queries
            active_mask = np.zeros(n_rows, dtype=bool)
            for s, e in slices_tr:
                if self.rng.rand() < self.subsample:
                    active_mask[s:e] = True

            g, h = self._compute_lambdamart_gh(scores_tr, y_rel_tr, groups_by_size, active_mask)
            act_rows = trainable_rows[active_mask[trainable_rows]]
            if len(act_rows) < 50:
                act_rows = trainable_rows

            tree = self._fit_tree(X_binned, bin_edges, g, h, act_rows)
            # Bake learning rate directly into leaf values so C++ inference needs zero extra multiply
            for nd in tree:
                if nd["is_leaf"]:
                    nd["threshold"] *= self.lr

            self.trees.append(tree)
            scores_tr += self.predict_tree(tree, X_tr)
            scores_va += self.predict_tree(tree, X_va)

            va_em, va_f1 = eval_ranking_metrics(scores_va, y_exact_va, y_f1_va, slices_va)
            va_metric = va_em + 0.3 * va_f1
            if va_metric > best_va_metric + 1e-6:
                best_va_metric = va_metric
                best_n_trees = t
                no_improve = 0
            else:
                no_improve += 1

            if t in (1, 10, 25, 50, 80, 120, 160, self.num_trees) or no_improve == 35:
                print(f"  [GBDT tree {t:3d}/{self.num_trees}] val_EM={va_em*100:.2f}% val_F1={va_f1*100:.2f}% (best@{best_n_trees})")
            if no_improve >= 35 and t >= 64:
                break

        self.trees = self.trees[:best_n_trees]
        print(f"  -> Selected {len(self.trees)} GBDT trees (early-stopped on val)")


def eval_ranking_metrics(scores: np.ndarray, y_exact: np.ndarray, y_f1: np.ndarray, slices: list):
    em = 0
    f1_sum = 0.0
    for s, e in slices:
        best_i = s + int(np.argmax(scores[s:e]))
        em += int(y_exact[best_i])
        f1_sum += float(y_f1[best_i])
    n = max(1, len(slices))
    return em / n, f1_sum / n


def export_reranker_v2_bin(path: str, cp_to_id: dict, model: BiCnnSurfaceEncoder, gbdt: HistogramLambdaMART):
    """Export single 64B-aligned zero-copy mmap binary matching reranker_v2_format.hpp."""
    buf = bytearray()

    def pad64():
        rem = len(buf) & 63
        if rem:
            buf.extend(b"\x00" * (64 - rem))

    def append_array(arr: np.ndarray):
        pad64()
        buf.extend(arr.tobytes())

    # Reserve 64-byte header
    buf.extend(b"\x00" * 64)

    # [1] char_map sorted by codepoint
    pad64()
    char_map_offset = len(buf)
    sorted_items = sorted(cp_to_id.items(), key=lambda kv: kv[0])
    for cp, cid in sorted_items:
        buf.extend(struct.pack("<IHH", cp, cid, 0))

    # [2] cnn_blob (exact tensor order in RerankerV2Header doc)
    pad64()
    cnn_blob_offset = len(buf)

    emb_w = model.emb.weight.detach().cpu().numpy().astype(np.float32)
    emb_w[0, :] = 0.0
    emb_q, emb_s = quantize_per_row_int8(emb_w)
    append_array(emb_q)
    append_array(emb_s)

    for conv in (model.conv1a, model.conv1b, model.conv2):
        # PyTorch Conv1d weight is [out_c, in_c, k] -> transpose to [out_c, k, in_c] for contiguous SIMD dot!
        w = conv.weight.detach().cpu().numpy().transpose(0, 2, 1).copy().astype(np.float32)
        b = conv.bias.detach().cpu().numpy().astype(np.float32)
        wq, ws = quantize_per_row_int8(w)
        append_array(wq)
        append_array(ws)
        append_array(b)

    fc1_w = model.fc1.weight.detach().cpu().numpy().astype(np.float32)
    fc1_b = model.fc1.bias.detach().cpu().numpy().astype(np.float32)
    fc1_q, fc1_s = quantize_per_row_int8(fc1_w)
    append_array(fc1_q)
    append_array(fc1_s)
    append_array(fc1_b)

    fc2_w = model.fc2.weight.detach().cpu().numpy().astype(np.float32)
    fc2_b = model.fc2.bias.detach().cpu().numpy().astype(np.float32)
    append_array(fc2_w)
    append_array(fc2_b)

    cnn_end_offset = len(buf)

    # [3] gbdt_trees
    pad64()
    gbdt_trees_offset = len(buf)
    flat_nodes = []
    for tree in gbdt.trees:
        off = len(flat_nodes)
        cnt = len(tree)
        buf.extend(struct.pack("<II", off, cnt))
        flat_nodes.extend(tree)

    # [4] gbdt_nodes
    pad64()
    gbdt_nodes_offset = len(buf)
    for nd in flat_nodes:
        buf.extend(struct.pack("<fiiHH", float(nd["threshold"]), int(nd["left"]), int(nd["right"]), int(nd["feature"]), int(nd["is_leaf"])))

    pad64()

    # Fill 64-byte header (exact layout of hp_ime::RerankerV2Header)
    header = struct.pack(
        "<8sIIHHHHHHHHHHIfIIIII",
        b"MYRNKV2\x00",
        1,                       # version
        0x03,                    # flags: has_cnn | has_gbdt
        model.vocab_size,
        len(sorted_items),
        model.emb_dim,
        model.c1a_out,
        model.c1b_out,
        model.c2_out,
        model.fc1_out,
        model.out_dim,
        len(gbdt.trees),
        K_GBDT_DIM,
        len(flat_nodes),
        float(gbdt.base_score),
        0,                       # reserved
        char_map_offset,
        cnn_blob_offset,
        gbdt_trees_offset,
        gbdt_nodes_offset,
    )
    assert len(header) == 64, f"Expected 64B header, got {len(header)}"
    buf[0:64] = header

    with open(path, "wb") as f:
        f.write(buf)

    cnn_kb = (cnn_end_offset - char_map_offset) / 1024.0
    gbdt_kb = (len(buf) - gbdt_trees_offset) / 1024.0
    total_kb = len(buf) / 1024.0
    print(f"\nExported {path}: total={total_kb:.1f} KiB ({total_kb/1024:.3f} MiB) | "
          f"CNN+Vocab={cnn_kb:.1f} KiB | GBDT={gbdt_kb:.1f} KiB ({len(gbdt.trees)} trees, {len(flat_nodes)} nodes)")
    assert cnn_kb <= 800.0, f"CNN exceeded 800 KiB: {cnn_kb}"
    assert total_kb <= 1536.0, f"Total binary exceeded 1.5 MiB: {total_kb}"


def main():
    t0 = time.time()
    print("=== Loading Stage 1 hard-negative datasets ===")
    tr_groups = load_dataset(os.path.join(CACHE_DIR, "stage2_dataset_train.tsv"))
    va_groups = load_dataset(os.path.join(CACHE_DIR, "stage2_dataset_val.tsv"))
    te_groups = load_dataset(os.path.join(CACHE_DIR, "stage2_dataset_test.tsv"))
    print(f"Loaded groups: train={len(tr_groups)}, val={len(va_groups)}, test={len(te_groups)}")

    cp_to_id, vocab_size = build_vocab(tr_groups, max_vocab=4096)
    print(f"Built char vocab: vocab_size={vocab_size} (char_map_count={len(cp_to_id)})")

    # 2-Fold Out-Of-Fold CNN predictions for unbiased GBDT stacking
    print("\n=== Step A1: 2-Fold OOF Bidirectional 1D-CNN for unbiased GBDT features ===")
    n_tr_rows = sum(len(g) for g in tr_groups)
    oof_cnn = np.zeros((n_tr_rows, K_CNN_OUT_DIM), dtype=np.float32)

    rng = np.random.RandomState(2026)
    fold_ids = rng.randint(0, 2, size=len(tr_groups))

    # Map group idx -> flat row slice
    tr_row_slices = []
    cur = 0
    for g in tr_groups:
        tr_row_slices.append((cur, cur + len(g)))
        cur += len(g)

    for fold in (0, 1):
        f_tr = [g for i, g in enumerate(tr_groups) if fold_ids[i] != fold]
        f_ho_idx = [i for i in range(len(tr_groups)) if fold_ids[i] == fold]
        f_ho = [tr_groups[i] for i in f_ho_idx]
        print(f"--- OOF Fold {fold+1}/2 (train={len(f_tr)}, holdout={len(f_ho)}) ---")
        f_model, _ = train_cnn_model(f_tr, va_groups, cp_to_id, vocab_size, epochs=12, seed=100 + fold)
        ho_pack = pack_groups_to_tensors(f_ho, cp_to_id)
        ho_out = eval_cnn_outputs(f_model, ho_pack)
        pos = 0
        for gi in f_ho_idx:
            s, e = tr_row_slices[gi]
            m = e - s
            oof_cnn[s:e] = ho_out[pos : pos + m]
            pos += m

    print("\n=== Step A2: Full-data Bidirectional 1D-CNN (for export & val/test) ===")
    full_cnn, _ = train_cnn_model(tr_groups, va_groups, cp_to_id, vocab_size, epochs=14, seed=42)
    va_pack = pack_groups_to_tensors(va_groups, cp_to_id)
    te_pack = pack_groups_to_tensors(te_groups, cp_to_id)
    va_cnn = eval_cnn_outputs(full_cnn, va_pack)
    te_cnn = eval_cnn_outputs(full_cnn, te_pack)

    print("\n=== Step B: Building 69-dim features & Training Histogram LambdaMART ===")
    X_tr, y_rel_tr, y_ex_tr, y_f1_tr, sl_tr = build_gbdt_features(tr_groups, oof_cnn)
    X_va, y_rel_va, y_ex_va, y_f1_va, sl_va = build_gbdt_features(va_groups, va_cnn)
    X_te, y_rel_te, y_ex_te, y_f1_te, sl_te = build_gbdt_features(te_groups, te_cnn)

    gbdt = HistogramLambdaMART(
        num_trees=180,
        max_depth=4,
        lr=0.06,
        l2_reg=8.0,
        min_child_hess=2.0,
        min_samples_leaf=20,
        min_split_gain=0.01,
        colsample=0.75,
        subsample=0.85,
        max_bins=64,
        seed=42,
    )
    gbdt.fit(X_tr, y_rel_tr, sl_tr, X_va, y_ex_va, y_f1_va, sl_va)

    # Report Top-15 Feature Importances
    print("\n=== GBDT Top-15 Feature Importance (by total gain) ===")
    total_gain = float(np.sum(gbdt.feat_gain)) + 1e-12
    fi_order = np.argsort(-gbdt.feat_gain)
    for rank, fi in enumerate(fi_order[:15], 1):
        pct = 100.0 * gbdt.feat_gain[fi] / total_gain
        print(f"  {rank:2d}. {FEATURE_NAMES[fi]:22s} gain={gbdt.feat_gain[fi]:10.2f} ({pct:5.2f}%) splits={gbdt.feat_splits[fi]}")

    # Compare Stage1 vs GruV1 vs CnnGbdtV2 on val and strict-holdout test
    print("\n=== Evaluation Summary (Stage1 vs GruV1 vs CnnGbdtV2) ===")
    for name, groups, X, y_ex, y_f1, sl in [
        ("VAL ", va_groups, X_va, y_ex_va, y_f1_va, sl_va),
        ("TEST", te_groups, X_te, y_ex_te, y_f1_te, sl_te),
    ]:
        s1_scores = -X[:, 0]  # negative total cost
        gru_scores = np.array([-int(r["s1"][0]) + int(r["gru"] * 600.0) for g in groups for r in g], dtype=np.float64)
        v2_scores = gbdt.predict(X)
        s1_em, s1_f1 = eval_ranking_metrics(s1_scores, y_ex, y_f1, sl)
        gr_em, gr_f1 = eval_ranking_metrics(gru_scores, y_ex, y_f1, sl)
        v2_em, v2_f1 = eval_ranking_metrics(v2_scores, y_ex, y_f1, sl)
        print(f"[{name}] Stage1 EM={s1_em*100:5.2f}% F1={s1_f1*100:5.2f}% | "
              f"GruV1 EM={gr_em*100:5.2f}% F1={gr_f1*100:5.2f}% | "
              f"CnnGbdtV2 EM={v2_em*100:5.2f}% F1={v2_f1*100:5.2f}% "
              f"(delta vs GruV1: {(v2_em-gr_em)*100:+.2f}% EM, {(v2_f1-gr_f1)*100:+.2f}% F1)")

    export_reranker_v2_bin(OUT_BIN, cp_to_id, full_cnn, gbdt)
    print(f"Total training time: {time.time() - t0:.1f}s")


if __name__ == "__main__":
    main()
