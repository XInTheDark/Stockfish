/*
  Stockfish, a UCI chess playing engine derived from Glaurung 2.1
  Copyright (C) 2004-2026 The Stockfish developers (see AUTHORS file)

  In-Search NNUE ReLU-Polytope Semantic Correction History.
  Extracts exact 32-bit binary ReLU activation orthants (ac_0 > 0, ac_1 > 0)
  inside NetworkArchitecture::propagate() in 2 SIMD instructions (< 1 ns),
  identifying NNUE's active piecewise-linear polytope. Maintains two thread-local
  16K gravity-updated correction tables (128 KB) plus a 32K depth>=2 main-search
  cache (256 KB) for TT hits with zero qsearch overhead.
*/

#ifndef ONLINE_POLYTOPE_H_INCLUDED
#define ONLINE_POLYTOPE_H_INCLUDED

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "history.h"
#include "types.h"

namespace Stockfish {

struct alignas(64) OnlineNnuePolytope {
    static constexpr usize TABLE_SIZE = 16384;
    static constexpr usize TABLE_MASK = TABLE_SIZE - 1;
    static constexpr usize CACHE_SIZE = 32768;
    static constexpr usize CACHE_MASK = CACHE_SIZE - 1;

    static constexpr int WEIGHT_AC0 = 8192;
    static constexpr int WEIGHT_AC1 = 8192;

    struct CacheEntry {
        u32 key32;
        u16 h0;
        u16 h1;
    };
    static_assert(sizeof(CacheEntry) == 8);

    // 128 KB correction tables + 256 KB depth>=2 main-search cache = 384 KB
    StatsEntry<i16, CORRECTION_HISTORY_LIMIT> corr0[COLOR_NB][TABLE_SIZE]{};
    StatsEntry<i16, CORRECTION_HISTORY_LIMIT> corr1[COLOR_NB][TABLE_SIZE]{};
    CacheEntry                                cache[CACHE_SIZE]{};

    void clear() {
        std::memset(corr0, 0, sizeof(corr0));
        std::memset(corr1, 0, sizeof(corr1));
        std::memset(cache, 0, sizeof(cache));
    }

    static inline u16 mix14(u32 mask) {
        return u16((((mask ^ (mask >> 16)) * 0x85EBCA6Bu) >> 18) & TABLE_MASK);
    }

    static inline void hash_polytope(u64 rawPoly, u16& outH0, u16& outH1) {
        outH0 = mix14(u32(rawPoly));
        outH1 = mix14(u32(rawPoly >> 32));
    }

    inline void store_polytope(Key posKey, u64 rawPoly, u16& outH0, u16& outH1) {
        hash_polytope(rawPoly, outH0, outH1);
        auto& e = cache[posKey & CACHE_MASK];
        e.key32 = u32(posKey >> 32) | 1u;
        e.h0    = outH0;
        e.h1    = outH1;
    }

    inline bool probe_cache(Key posKey, u16& outH0, u16& outH1) const {
        const auto& e = cache[posKey & CACHE_MASK];
        if (e.key32 == (u32(posKey >> 32) | 1u))
        {
            outH0 = e.h0;
            outH1 = e.h1;
            return true;
        }
        return false;
    }

    inline int lookup_correction(Color stm, u16 h0, u16 h1) const {
        return WEIGHT_AC0 * int(corr0[stm][h0]) + WEIGHT_AC1 * int(corr1[stm][h1]);
    }

    inline void update(Color stm, u16 h0, u16 h1, int bonus) {
        corr0[stm][h0] << bonus;
        corr1[stm][h1] << bonus;
    }
};

}  // namespace Stockfish

#endif
