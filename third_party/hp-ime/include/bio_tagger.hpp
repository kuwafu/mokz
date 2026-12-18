#pragma once
#include "bio_tagger_format.hpp"
#include "mapped_file.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string_view>

#if defined(__SSE4_1__)
#include <smmintrin.h>
#endif

namespace hp_ime {

// Stage1Workspace 内に埋め込む BIO Tagger 固定ワークスペース（ゼロヒープ・スタック外配置）
struct BioTaggerWorkspace {
    static constexpr size_t kBufElems = kBioTaggerMaxLen * kBioTaggerMaxHidden;
    alignas(64) float   buf_a[kBufElems];
    alignas(64) float   buf_b[kBufElems];
    alignas(64) int16_t q_in[kBufElems];
    alignas(64) float   act_scale[kBioTaggerMaxLen];
};

struct BioPrediction {
    bool     valid            = false;
    uint16_t split_raw_offset = 0;     // [0, split_raw_offset) = EN, [split_raw_offset, L) = JA
    float    confidence       = 0.0f;  // min(P(B-EN at 0), P(B-JA at k))
};

// 純粋 C++20 ゼロコピー mmap / ゼロヒープ OOV 限定 1D-CNN BIO Tagger
class BioTagger {
public:
    BioTagger() = default;
    ~BioTagger() = default;

    BioTagger(const BioTagger&) = delete;
    BioTagger& operator=(const BioTagger&) = delete;

    bool init(const std::filesystem::path& path) {
        reset();
        if (path.empty()) return false;
        if (!file_.open(path, true)) return false;
        if (!initFromMemory(file_.data(), file_.size())) {
            reset();
            return false;
        }
        return true;
    }

    bool init(const char* path_utf8) {
        reset();
        if (!path_utf8 || !*path_utf8) return false;
        if (!file_.openUtf8(path_utf8, true)) return false;
        if (!initFromMemory(file_.data(), file_.size())) {
            reset();
            return false;
        }
        return true;
    }

    static constexpr uint32_t kBioVocabSize    = 128u;
    static constexpr uint32_t kBioMaxKernel    = 7u;
    static constexpr float    kBioQuantMinAbs  = 1e-8f;
    static constexpr float    kBioQuantMaxVal  = 255.0f;

    bool initFromMemory(const void* data, size_t size) noexcept {
        resetPointers();
        if (!data || size < sizeof(BioTaggerHeader)) return false;

        const char* base = static_cast<const char*>(data);
        BioTaggerHeader hdr{};
        std::memcpy(&hdr, base, sizeof(hdr));
        if (std::memcmp(hdr.magic, "MOKZBIO1", 8) != 0) return false;
        if (hdr.version != kBioTaggerFormatVersion) return false;
        if (hdr.vocab_size != kBioVocabSize) return false;
        if (hdr.max_len == 0u || hdr.max_len > kBioTaggerMaxLen) return false;
        if (hdr.embed_dim == 0u || hdr.embed_dim > kBioTaggerMaxHidden) return false;
        if (hdr.hidden_dim == 0u || hdr.hidden_dim > kBioTaggerMaxHidden) return false;
        const uint32_t nlayers = hdr.num_layers;
        if (nlayers == 0u || nlayers > kBioTaggerMaxLayers) return false;
        if (hdr.num_classes != kBioTaggerNumClasses) return false;
        if ((hdr.weights_offset & 63u) != 0u || hdr.weights_offset > size) return false;

        auto isPtrAligned = [](const void* p, size_t align) noexcept -> bool {
            return (reinterpret_cast<uintptr_t>(p) & (align - 1u)) == 0u;
        };
        auto allFinite = [](const float* p, size_t n) noexcept -> bool {
            for (size_t i = 0; i < n; ++i) {
                if (!std::isfinite(p[i])) return false;
            }
            return true;
        };

        size_t off = hdr.weights_offset;
        auto takeBlock = [&](size_t bytes) noexcept -> const char* {
            if (off > (std::numeric_limits<size_t>::max)() - 63u) return nullptr;
            off = static_cast<size_t>(align64(off));
            if (off > size || bytes > size - off) return nullptr;
            const char* p = base + off;
            off += bytes;
            return p;
        };

        const char* eq = takeBlock(static_cast<size_t>(hdr.vocab_size) * hdr.embed_dim);
        const char* es = takeBlock(static_cast<size_t>(hdr.vocab_size) * sizeof(float));
        if (!eq || !es || !isPtrAligned(es, alignof(float))) return false;
        const auto* emb_scale = reinterpret_cast<const float*>(es);
        if (!allFinite(emb_scale, hdr.vocab_size)) return false;

        ConvLayer layers[kBioTaggerMaxLayers]{};
        for (uint32_t l = 0; l < nlayers; ++l) {
            const uint32_t ic = (l == 0) ? hdr.embed_dim : hdr.hidden_dim;
            const uint32_t oc = hdr.hidden_dim;
            const uint32_t k  = hdr.kernel_sizes[l];
            if (k == 0 || (k & 1u) == 0u || k > kBioMaxKernel) return false;

            const char* wq = takeBlock(static_cast<size_t>(oc) * k * ic);
            const char* ws = takeBlock(static_cast<size_t>(oc) * sizeof(float));
            const char* wb = takeBlock(static_cast<size_t>(oc) * sizeof(float));
            if (!wq || !ws || !wb ||
                !isPtrAligned(ws, alignof(float)) || !isPtrAligned(wb, alignof(float))) {
                return false;
            }
            const auto* f_ws = reinterpret_cast<const float*>(ws);
            const auto* f_wb = reinterpret_cast<const float*>(wb);
            if (!allFinite(f_ws, oc) || !allFinite(f_wb, oc)) return false;

            layers[l].w_q    = reinterpret_cast<const int8_t*>(wq);
            layers[l].scale  = f_ws;
            layers[l].bias   = f_wb;
            layers[l].in_c   = ic;
            layers[l].out_c  = oc;
            layers[l].kernel = k;
        }

        const char* hq = takeBlock(static_cast<size_t>(hdr.num_classes) * hdr.hidden_dim);
        const char* hs = takeBlock(static_cast<size_t>(hdr.num_classes) * sizeof(float));
        const char* hb = takeBlock(static_cast<size_t>(hdr.num_classes) * sizeof(float));
        if (!hq || !hs || !hb ||
            !isPtrAligned(hs, alignof(float)) || !isPtrAligned(hb, alignof(float))) {
            return false;
        }
        const auto* f_hs = reinterpret_cast<const float*>(hs);
        const auto* f_hb = reinterpret_cast<const float*>(hb);
        if (!allFinite(f_hs, hdr.num_classes) || !allFinite(f_hb, hdr.num_classes)) return false;

        hdr_storage_ = hdr;
        hdr_         = &hdr_storage_;
        num_layers_  = nlayers;
        emb_q_       = reinterpret_cast<const int8_t*>(eq);
        emb_scale_   = emb_scale;
        for (uint32_t l = 0; l < nlayers; ++l) {
            layers_[l] = layers[l];
        }
        head_w_q_   = reinterpret_cast<const int8_t*>(hq);
        head_scale_ = f_hs;
        head_bias_  = f_hb;
        byte_size_  = size;
        return true;
    }

    void reset() noexcept {
        resetPointers();
        file_.close();
    }

    bool isInitialized() const noexcept { return hdr_ != nullptr; }
    size_t byteSize() const noexcept { return byte_size_; }
    uint32_t totalParams() const noexcept { return hdr_ ? hdr_->total_params : 0u; }

    // ゼロヒープ・スレッド安全推論: OOV 生 ASCII 文字列から [0, k)=EN, [k, L)=JA 境界を予測
    BioPrediction predictBoundary(
        BioTaggerWorkspace& ws,
        std::string_view raw_ascii,
        float min_confidence = 0.75f
    ) const noexcept {
        BioPrediction out{};
        if (!hdr_ || raw_ascii.size() < 4) return out;

        const size_t L = std::min<size_t>(raw_ascii.size(), hdr_->max_len);
        const uint32_t edim = hdr_->embed_dim;
        const uint32_t hdim = hdr_->hidden_dim;

        // 1. Embedding lookup + dequantize -> ws.buf_a [L, edim]
        for (size_t t = 0; t < L; ++t) {
            const unsigned char ch = static_cast<unsigned char>(raw_ascii[t]);
            const uint32_t tok     = (ch < 128u) ? static_cast<uint32_t>(ch) : 0u;
            const int8_t* src_q    = emb_q_ + static_cast<size_t>(tok) * edim;
            const float s          = emb_scale_[tok];
            float* dst             = ws.buf_a + t * edim;
            for (uint32_t d = 0; d < edim; ++d) {
                dst[d] = static_cast<float>(src_q[d]) * s;
            }
        }

        // 2. 1D-CNN layers (層共通 INT16 量子化 + SSE4.1 _mm_madd_epi16 + 4チャネル同時タイリング)
        float* src = ws.buf_a;
        float* dst = ws.buf_b;
        for (uint32_t l = 0; l < num_layers_; ++l) {
            const ConvLayer& ly = layers_[l];
            const uint32_t ic   = ly.in_c;
            const uint32_t oc   = ly.out_c;
            const uint32_t k    = ly.kernel;
            const uint32_t pad  = k / 2u;
            const bool residual = (l > 0u);

            // 入力活性全体 [L, ic] を単一スケールで INT16 (-255..+255) へ量子化
            // -> 全カーネルタップ ki を跨いで int32 累算でき、水平リダクションを 1 回/出力チャネルへ削減
            const size_t total_in = L * ic;
            float max_a = 0.0f;
            for (size_t idx = 0; idx < total_in; ++idx) {
                const float v = std::isfinite(src[idx]) ? src[idx] : 0.0f;
                const float a = std::fabs(v);
                if (a > max_a) max_a = a;
            }
            const float act_sc = (max_a > kBioQuantMinAbs) ? (max_a * (1.0f / kBioQuantMaxVal)) : 1.0f;
            const float inv_sc = (max_a > kBioQuantMinAbs) ? (kBioQuantMaxVal / max_a) : 0.0f;
            for (size_t idx = 0; idx < total_in; ++idx) {
                const float v      = std::isfinite(src[idx]) ? src[idx] : 0.0f;
                const float scaled = std::clamp(v * inv_sc, -kBioQuantMaxVal, kBioQuantMaxVal);
                ws.q_in[idx] = static_cast<int16_t>(scaled + (scaled >= 0.0f ? 0.5f : -0.5f));
            }

            const size_t w_oc_stride = static_cast<size_t>(k) * ic;
            for (size_t t = 0; t < L; ++t) {
                const uint32_t ki_min = (t < pad) ? static_cast<uint32_t>(pad - t) : 0u;
                const uint32_t ki_max = (t + k - 1u - pad < L)
                                            ? k
                                            : static_cast<uint32_t>(L - t + pad);
                float* out_row = dst + t * oc;
                const float* res_row = residual ? (src + t * oc) : nullptr;

                uint32_t o = 0;
#if defined(__SSE4_1__)
                for (; o + 4 <= oc; o += 4) {
                    __m128i acc0 = _mm_setzero_si128();
                    __m128i acc1 = _mm_setzero_si128();
                    __m128i acc2 = _mm_setzero_si128();
                    __m128i acc3 = _mm_setzero_si128();
                    int32_t tail0 = 0;
                    int32_t tail1 = 0;
                    int32_t tail2 = 0;
                    int32_t tail3 = 0;
                    const int8_t* w0_base = ly.w_q + static_cast<size_t>(o + 0) * w_oc_stride;
                    const int8_t* w1_base = ly.w_q + static_cast<size_t>(o + 1) * w_oc_stride;
                    const int8_t* w2_base = ly.w_q + static_cast<size_t>(o + 2) * w_oc_stride;
                    const int8_t* w3_base = ly.w_q + static_cast<size_t>(o + 3) * w_oc_stride;

                    for (uint32_t ki = ki_min; ki < ki_max; ++ki) {
                        const int16_t* a_ptr = ws.q_in + (t + ki - pad) * ic;
                        const size_t k_off = static_cast<size_t>(ki) * ic;
                        const int8_t* p0 = w0_base + k_off;
                        const int8_t* p1 = w1_base + k_off;
                        const int8_t* p2 = w2_base + k_off;
                        const int8_t* p3 = w3_base + k_off;
                        uint32_t i = 0;
                        for (; i + 16 <= ic; i += 16) {
                            const __m128i a_lo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a_ptr + i));
                            const __m128i a_hi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a_ptr + i + 8));

                            const __m128i b0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p0 + i));
                            acc0 = _mm_add_epi32(acc0, _mm_madd_epi16(a_lo, _mm_cvtepi8_epi16(b0)));
                            acc0 = _mm_add_epi32(acc0, _mm_madd_epi16(a_hi, _mm_cvtepi8_epi16(_mm_srli_si128(b0, 8))));

                            const __m128i b1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p1 + i));
                            acc1 = _mm_add_epi32(acc1, _mm_madd_epi16(a_lo, _mm_cvtepi8_epi16(b1)));
                            acc1 = _mm_add_epi32(acc1, _mm_madd_epi16(a_hi, _mm_cvtepi8_epi16(_mm_srli_si128(b1, 8))));

                            const __m128i b2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p2 + i));
                            acc2 = _mm_add_epi32(acc2, _mm_madd_epi16(a_lo, _mm_cvtepi8_epi16(b2)));
                            acc2 = _mm_add_epi32(acc2, _mm_madd_epi16(a_hi, _mm_cvtepi8_epi16(_mm_srli_si128(b2, 8))));

                            const __m128i b3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p3 + i));
                            acc3 = _mm_add_epi32(acc3, _mm_madd_epi16(a_lo, _mm_cvtepi8_epi16(b3)));
                            acc3 = _mm_add_epi32(acc3, _mm_madd_epi16(a_hi, _mm_cvtepi8_epi16(_mm_srli_si128(b3, 8))));
                        }
                        // M-7: ic が 16 の倍数でない場合の端数チャネルをスカラ補完
                        for (; i < ic; ++i) {
                            const int32_t av = static_cast<int32_t>(a_ptr[i]);
                            tail0 += av * static_cast<int32_t>(p0[i]);
                            tail1 += av * static_cast<int32_t>(p1[i]);
                            tail2 += av * static_cast<int32_t>(p2[i]);
                            tail3 += av * static_cast<int32_t>(p3[i]);
                        }
                    }
                    // 4 本の int32 ベクトルを並列水平加算 (phaddd 2 回で 4 要素同時完成!)
                    const __m128i h01  = _mm_hadd_epi32(acc0, acc1);
                    const __m128i h23  = _mm_hadd_epi32(acc2, acc3);
                    const __m128i tail = _mm_set_epi32(tail3, tail2, tail1, tail0);
                    const __m128i h    = _mm_add_epi32(_mm_hadd_epi32(h01, h23), tail);
                    __m128 vf = _mm_mul_ps(_mm_cvtepi32_ps(h),
                                           _mm_mul_ps(_mm_set1_ps(act_sc), _mm_loadu_ps(ly.scale + o)));
                    vf = _mm_add_ps(vf, _mm_loadu_ps(ly.bias + o));
                    if (residual) {
                        vf = _mm_add_ps(vf, _mm_loadu_ps(res_row + o));
                    }
                    vf = _mm_max_ps(vf, _mm_setzero_ps());
                    _mm_storeu_ps(out_row + o, vf);
                }
#endif
                for (; o < oc; ++o) {
                    int32_t idot = 0;
                    const int8_t* w_base = ly.w_q + static_cast<size_t>(o) * w_oc_stride;
                    for (uint32_t ki = ki_min; ki < ki_max; ++ki) {
                        const size_t src_t = t + ki - pad;
                        idot += dotI16I8(
                            ws.q_in + src_t * ic, w_base + static_cast<size_t>(ki) * ic, ic);
                    }
                    float v = static_cast<float>(idot) * act_sc * ly.scale[o] + ly.bias[o];
                    if (residual) v += res_row[o];
                    out_row[o] = (v > 0.0f) ? v : 0.0f;
                }
            }
            std::swap(src, dst);
        }

        // 3. 1x1 Linear Head -> 4-class softmax & argmax BIO sequence
        uint8_t tags[kBioTaggerMaxLen];
        float   b_en_prob0 = 0.0f;
        float   b_ja_probs[kBioTaggerMaxLen];

        for (size_t t = 0; t < L; ++t) {
            const float* feat = src + t * hdim;
            float logits[4];
            float max_l = -1e30f;
            for (uint32_t c = 0; c < 4u; ++c) {
                const float v = dotF32I8(feat, head_w_q_ + static_cast<size_t>(c) * hdim, hdim) *
                                    head_scale_[c] +
                                head_bias_[c];
                logits[c] = v;
                if (v > max_l) max_l = v;
            }
            float exps[4];
            float sum_e = 0.0f;
            uint8_t best_c = 0;
            for (uint32_t c = 0; c < 4u; ++c) {
                if (logits[c] > logits[best_c]) best_c = static_cast<uint8_t>(c);
                exps[c] = std::exp(logits[c] - max_l);
                sum_e += exps[c];
            }
            tags[t] = best_c;
            const float inv_s = (sum_e > 0.0f) ? (1.0f / sum_e) : 0.0f;
            if (t == 0) b_en_prob0 = exps[kBioBEn] * inv_s;
            b_ja_probs[t] = exps[kBioBJa] * inv_s;
        }

        // 4. 厳格 BIO パターン検証: B-EN, I-EN*, B-JA, I-JA*
        if (tags[0] != kBioBEn) return out;
        size_t k = 1;
        while (k < L && tags[k] == kBioIEn) ++k;
        if (k < 2 || k >= L || tags[k] != kBioBJa) return out;
        for (size_t j = k + 1; j < L; ++j) {
            if (tags[j] != kBioIJa) return out;
        }

        const float conf = std::min(b_en_prob0, b_ja_probs[k]);
        if (conf < min_confidence) return out;

        out.valid            = true;
        out.split_raw_offset = static_cast<uint16_t>(k);
        out.confidence       = conf;
        return out;
    }

private:
    struct ConvLayer {
        const int8_t* w_q    = nullptr;
        const float*  scale  = nullptr;
        const float*  bias   = nullptr;
        uint32_t      in_c   = 0;
        uint32_t      out_c  = 0;
        uint32_t      kernel = 0;
    };

    static inline int32_t dotI16I8(const int16_t* a, const int8_t* b, size_t n) noexcept {
#if defined(__SSE4_1__)
        __m128i acc0 = _mm_setzero_si128();
        __m128i acc1 = _mm_setzero_si128();
        size_t i = 0;
        for (; i + 16 <= n; i += 16) {
            const __m128i wb = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i));
            const __m128i w0 = _mm_cvtepi8_epi16(wb);
            const __m128i w1 = _mm_cvtepi8_epi16(_mm_srli_si128(wb, 8));
            const __m128i a0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i));
            const __m128i a1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i + 8));
            acc0 = _mm_add_epi32(acc0, _mm_madd_epi16(a0, w0));
            acc1 = _mm_add_epi32(acc1, _mm_madd_epi16(a1, w1));
        }
        __m128i sum = _mm_add_epi32(acc0, acc1);
        sum = _mm_add_epi32(sum, _mm_srli_si128(sum, 8));
        sum = _mm_add_epi32(sum, _mm_srli_si128(sum, 4));
        int32_t res = _mm_cvtsi128_si32(sum);
        for (; i < n; ++i) res += static_cast<int32_t>(a[i]) * static_cast<int32_t>(b[i]);
        return res;
#else
        int32_t res = 0;
        for (size_t i = 0; i < n; ++i) {
            res += static_cast<int32_t>(a[i]) * static_cast<int32_t>(b[i]);
        }
        return res;
#endif
    }

    static inline float dotF32I8(const float* a, const int8_t* b, size_t n) noexcept {
#if defined(__SSE4_1__)
        __m128 sum0 = _mm_setzero_ps();
        __m128 sum1 = _mm_setzero_ps();
        __m128 sum2 = _mm_setzero_ps();
        __m128 sum3 = _mm_setzero_ps();
        size_t i = 0;
        for (; i + 16 <= n; i += 16) {
            const __m128i bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i));
            const __m128i i0 = _mm_cvtepi8_epi32(bytes);
            const __m128i i1 = _mm_cvtepi8_epi32(_mm_srli_si128(bytes, 4));
            const __m128i i2 = _mm_cvtepi8_epi32(_mm_srli_si128(bytes, 8));
            const __m128i i3 = _mm_cvtepi8_epi32(_mm_srli_si128(bytes, 12));
            sum0 = _mm_add_ps(sum0, _mm_mul_ps(_mm_loadu_ps(a + i),      _mm_cvtepi32_ps(i0)));
            sum1 = _mm_add_ps(sum1, _mm_mul_ps(_mm_loadu_ps(a + i + 4),  _mm_cvtepi32_ps(i1)));
            sum2 = _mm_add_ps(sum2, _mm_mul_ps(_mm_loadu_ps(a + i + 8),  _mm_cvtepi32_ps(i2)));
            sum3 = _mm_add_ps(sum3, _mm_mul_ps(_mm_loadu_ps(a + i + 12), _mm_cvtepi32_ps(i3)));
        }
        __m128 sum  = _mm_add_ps(_mm_add_ps(sum0, sum1), _mm_add_ps(sum2, sum3));
        __m128 shuf = _mm_movehdup_ps(sum);
        __m128 sums = _mm_add_ps(sum, shuf);
        shuf        = _mm_movehl_ps(shuf, sums);
        sums        = _mm_add_ss(sums, shuf);
        float acc   = _mm_cvtss_f32(sums);
        for (; i < n; ++i) acc += a[i] * static_cast<float>(b[i]);
        return acc;
#else
        float acc = 0.0f;
        for (size_t i = 0; i < n; ++i) {
            acc += a[i] * static_cast<float>(b[i]);
        }
        return acc;
#endif
    }

    void resetPointers() noexcept {
        hdr_        = nullptr;
        num_layers_ = 0;
        emb_q_      = nullptr;
        emb_scale_  = nullptr;
        for (auto& l : layers_) l = ConvLayer{};
        head_w_q_   = nullptr;
        head_scale_ = nullptr;
        head_bias_  = nullptr;
        byte_size_  = 0;
    }

    MappedFile             file_;
    BioTaggerHeader        hdr_storage_{};
    const BioTaggerHeader* hdr_        = nullptr;
    uint32_t               num_layers_ = 0;
    const int8_t*          emb_q_      = nullptr;
    const float*           emb_scale_  = nullptr;
    ConvLayer              layers_[kBioTaggerMaxLayers]{};
    const int8_t*          head_w_q_   = nullptr;
    const float*           head_scale_ = nullptr;
    const float*           head_bias_  = nullptr;
    size_t                 byte_size_  = 0;
};

} // namespace hp_ime
