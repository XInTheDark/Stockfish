/*
  Stockfish, a UCI chess playing engine derived from Glaurung 2.1
  Copyright (C) 2004-2026 The Stockfish developers (see AUTHORS file)

  Fast Prior-Anchored On-Policy Contextual Residual LMR Learner.
  Anchors online logistic AdaGrad to a globally fitted 16D fail-high log-odds prior W_PRIOR
  so the online weight vector wDelta learns only the position-specific deviation (preventing
  double-counting of Stockfish's baseline LMR formula). Uses single-register AVX-512 / AVX2
  SIMD operations and a branchless algebraic sigmoid (zero std::exp, 128-byte L1 footprint).
*/

#ifndef ONLINE_LMR_H_INCLUDED
#define ONLINE_LMR_H_INCLUDED

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "types.h"

#if defined(USE_AVX512) || defined(USE_AVX2)
    #include <immintrin.h>
#endif

namespace Stockfish {

struct alignas(64) OnlineLmrLearner {
    static constexpr int   DIM      = 16;
    static constexpr float INIT_G2  = 4.0f;
    static constexpr float LR       = 0.08f;
    static constexpr float L2_DECAY = 0.005f;
    static constexpr float G2_DECAY = 0.998f;
    static constexpr float R_SCALE  = 768.0f;  // 1.0 residual logit -> 0.75 ply adjustment
    static constexpr int   MAX_ADJ  = 1024;    // cap at +/- 1.0 ply

    // Globally fitted 16D fail-high log-odds prior (zero-cost register features)
    alignas(64) static constexpr float W_PRIOR[DIM] = {
      -3.0259f, 0.1733f, -1.7900f, -1.6546f, 0.7674f, -2.8514f, 1.7529f, 7.3203f,
       3.7025f, 3.0841f, -0.2755f,  0.3620f, -0.3451f, 0.5056f, 0.2290f, 0.3678f
    };

    alignas(64) float wDelta[DIM]{};
    alignas(64) float g2[DIM]{};
    u32               samples = 0;

    void clear() {
        std::memset(wDelta, 0, sizeof(wDelta));
        for (int i = 0; i < DIM; ++i)
            g2[i] = INIT_G2;
        samples = 0;
    }

    void new_search() {
        for (int i = 0; i < DIM; ++i)
        {
            wDelta[i] *= 0.5f;
            g2[i] = std::max(INIT_G2, g2[i] * 0.25f);
        }
        samples /= 2;
    }

    // Fast branchless algebraic sigmoid (zero std::exp)
    static inline float fast_sigmoid(float z) {
        return 0.5f + 0.5f * z / std::sqrt(3.0f + z * z);
    }

    inline void predict(const float x[DIM], int& outDeltaR, float& outProb) const {
#if defined(USE_AVX512)
        const __m512 vx = _mm512_load_ps(x);
        const __m512 vp = _mm512_load_ps(W_PRIOR);
        const __m512 vd = _mm512_load_ps(wDelta);
        const float  z0 = _mm512_reduce_add_ps(_mm512_mul_ps(vx, vp));
        float        dz = _mm512_reduce_add_ps(_mm512_mul_ps(vx, vd));
#elif defined(USE_AVX2)
        const __m256 x0 = _mm256_load_ps(x);
        const __m256 x1 = _mm256_load_ps(x + 8);
        __m256       sp = _mm256_add_ps(_mm256_mul_ps(x0, _mm256_load_ps(W_PRIOR)),
                                        _mm256_mul_ps(x1, _mm256_load_ps(W_PRIOR + 8)));
        __m256       sd = _mm256_add_ps(_mm256_mul_ps(x0, _mm256_load_ps(wDelta)),
                                        _mm256_mul_ps(x1, _mm256_load_ps(wDelta + 8)));
        auto         hsum = [](__m256 v) {
            __m128 lo = _mm256_castps256_ps128(v);
            __m128 hi = _mm256_extractf128_ps(v, 1);
            __m128 s  = _mm_add_ps(lo, hi);
            s         = _mm_add_ps(s, _mm_movehl_ps(s, s));
            s         = _mm_add_ss(s, _mm_shuffle_ps(s, s, 1));
            return _mm_cvtss_f32(s);
        };
        const float z0 = hsum(sp);
        float       dz = hsum(sd);
#else
        float z0 = 0.0f, dz = 0.0f;
        for (int i = 0; i < DIM; ++i)
        {
            z0 += W_PRIOR[i] * x[i];
            dz += wDelta[i] * x[i];
        }
#endif
        dz      = std::clamp(dz, -2.5f, 2.5f);
        outProb = fast_sigmoid(std::clamp(z0 + dz, -10.0f, 10.0f));
        if (samples < 64)
            outDeltaR = 0;
        else
            outDeltaR = std::clamp(-int(dz * R_SCALE), -MAX_ADJ, MAX_ADJ);
    }

    inline void update(const float x[DIM], float predProb, bool failedHigh) {
        const float err = (failedHigh ? 1.0f : 0.0f) - predProb;
#if defined(USE_AVX512)
        const __m512 vx     = _mm512_load_ps(x);
        __m512       vw     = _mm512_load_ps(wDelta);
        __m512       vg     = _mm512_load_ps(g2);
        const __m512 vErr   = _mm512_set1_ps(err);
        const __m512 vL2    = _mm512_set1_ps(L2_DECAY);
        const __m512 vDecay = _mm512_set1_ps(G2_DECAY);
        const __m512 vLr    = _mm512_set1_ps(LR);
        const __m512 vEps   = _mm512_set1_ps(1e-4f);
        const __m512 vMin   = _mm512_set1_ps(-2.0f);
        const __m512 vMax   = _mm512_set1_ps(2.0f);

        const __m512 grad = _mm512_fnmadd_ps(vL2, vw, _mm512_mul_ps(vErr, vx));
        vg                = _mm512_fmadd_ps(grad, grad, _mm512_mul_ps(vDecay, vg));
        vw                = _mm512_add_ps(
          vw, _mm512_mul_ps(vLr, _mm512_mul_ps(grad, _mm512_rsqrt14_ps(_mm512_add_ps(vg, vEps)))));
        vw = _mm512_min_ps(vMax, _mm512_max_ps(vMin, vw));
        _mm512_store_ps(wDelta, vw);
        _mm512_store_ps(g2, vg);
#elif defined(USE_AVX2)
        const __m256 vErr   = _mm256_set1_ps(err);
        const __m256 vL2    = _mm256_set1_ps(L2_DECAY);
        const __m256 vDecay = _mm256_set1_ps(G2_DECAY);
        const __m256 vLr    = _mm256_set1_ps(LR);
        const __m256 vEps   = _mm256_set1_ps(1e-4f);
        const __m256 vMin   = _mm256_set1_ps(-2.0f);
        const __m256 vMax   = _mm256_set1_ps(2.0f);
        for (int o = 0; o < DIM; o += 8)
        {
            const __m256 vx   = _mm256_load_ps(x + o);
            __m256       vw   = _mm256_load_ps(wDelta + o);
            __m256       vg   = _mm256_load_ps(g2 + o);
            const __m256 grad = _mm256_sub_ps(_mm256_mul_ps(vErr, vx), _mm256_mul_ps(vL2, vw));
            vg                = _mm256_add_ps(_mm256_mul_ps(grad, grad), _mm256_mul_ps(vDecay, vg));
            vw                = _mm256_add_ps(
              vw, _mm256_mul_ps(vLr, _mm256_mul_ps(grad, _mm256_rsqrt_ps(_mm256_add_ps(vg, vEps)))));
            vw = _mm256_min_ps(vMax, _mm256_max_ps(vMin, vw));
            _mm256_store_ps(wDelta + o, vw);
            _mm256_store_ps(g2 + o, vg);
        }
#else
        for (int i = 0; i < DIM; ++i)
        {
            const float grad = err * x[i] - L2_DECAY * wDelta[i];
            g2[i]            = G2_DECAY * g2[i] + grad * grad;
            wDelta[i]        = std::clamp(wDelta[i] + LR * grad / std::sqrt(g2[i] + 1e-4f), -2.0f, 2.0f);
        }
#endif
        ++samples;
    }
};

}  // namespace Stockfish

#endif
