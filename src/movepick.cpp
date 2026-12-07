/*
  Stockfish, a UCI chess playing engine derived from Glaurung 2.1
  Copyright (C) 2004-2026 The Stockfish developers (see AUTHORS file)

  Stockfish is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Stockfish is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "movepick.h"

#include <cassert>
#include <limits>
#include <utility>

#include "bitboard.h"
#include "misc.h"
#include "position.h"

#if defined(USE_AVX512) || defined(USE_AVX2)
    #include <immintrin.h>
#endif

namespace Stockfish {

enum Stages : i8 {
    TT,
    INIT_FIRST_STAGE,

    GOOD_CAPTURE,
    GOOD_QUIET,
    BAD_CAPTURES,
    BAD_QUIETS,

    QSEARCH,

    EVASION,

    PROBCUT,
};

namespace {

constexpr i32 SCORE_MIN = std::numeric_limits<i32>::min();

#if defined(USE_AVX512)
constexpr int SIMD_LANES = 16;

sf_always_inline i32 hmax_epi32(__m512i v) {
    __m256i m256 = _mm256_max_epi32(_mm512_castsi512_si256(v), _mm512_extracti32x8_epi32(v, 1));
    __m128i m128 = _mm_max_epi32(_mm256_castsi256_si128(m256), _mm256_extracti128_si256(m256, 1));
    m128         = _mm_max_epi32(m128, _mm_shuffle_epi32(m128, 0x4E));
    m128         = _mm_max_epi32(m128, _mm_shuffle_epi32(m128, 0xB1));
    return _mm_cvtsi128_si32(m128);
}

sf_always_inline std::pair<int, i32> pick_best_index(const i32* scores, int paddedCount) {
    if (paddedCount == 16)
    {
        const __m512i   v      = _mm512_load_si512(scores);
        const i32       maxVal = hmax_epi32(v);
        const __mmask16 eq     = _mm512_cmpeq_epi32_mask(v, _mm512_set1_epi32(maxVal));
        return {int(lsb(u64(eq))), maxVal};
    }
    if (paddedCount == 32)
    {
        const __m512i v0     = _mm512_load_si512(scores);
        const __m512i v1     = _mm512_load_si512(scores + 16);
        const i32     maxVal = hmax_epi32(_mm512_max_epi32(v0, v1));
        const __m512i mv     = _mm512_set1_epi32(maxVal);
        const u32     eq0    = _mm512_cmpeq_epi32_mask(v0, mv);
        if (eq0)
            return {int(lsb(u64(eq0))), maxVal};
        const u32 eq1 = _mm512_cmpeq_epi32_mask(v1, mv);
        return {16 + int(lsb(u64(eq1))), maxVal};
    }

    __m512i vmax = _mm512_load_si512(scores);
    for (int i = 16; i < paddedCount; i += 16)
        vmax = _mm512_max_epi32(vmax, _mm512_load_si512(scores + i));

    const i32     maxVal = hmax_epi32(vmax);
    const __m512i mv     = _mm512_set1_epi32(maxVal);
    for (int i = 0; i < paddedCount; i += 16)
    {
        const u32 eq = _mm512_cmpeq_epi32_mask(_mm512_load_si512(scores + i), mv);
        if (eq)
            return {i + int(lsb(u64(eq))), maxVal};
    }
    assert(false);
    sf_unreachable();
}

#elif defined(USE_AVX2)
constexpr int SIMD_LANES = 8;

sf_always_inline i32 hmax_epi32(__m256i v) {
    __m128i m128 = _mm_max_epi32(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1));
    m128         = _mm_max_epi32(m128, _mm_shuffle_epi32(m128, 0x4E));
    m128         = _mm_max_epi32(m128, _mm_shuffle_epi32(m128, 0xB1));
    return _mm_cvtsi128_si32(m128);
}

sf_always_inline std::pair<int, i32> pick_best_index(const i32* scores, int paddedCount) {
    if (paddedCount == 8)
    {
        const __m256i v      = _mm256_load_si256(reinterpret_cast<const __m256i*>(scores));
        const i32     maxVal = hmax_epi32(v);
        const u32     eq =
          _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(v, _mm256_set1_epi32(maxVal))));
        return {int(lsb(u64(eq))), maxVal};
    }
    if (paddedCount == 16)
    {
        const __m256i v0     = _mm256_load_si256(reinterpret_cast<const __m256i*>(scores));
        const __m256i v1     = _mm256_load_si256(reinterpret_cast<const __m256i*>(scores + 8));
        const i32     maxVal = hmax_epi32(_mm256_max_epi32(v0, v1));
        const __m256i mv     = _mm256_set1_epi32(maxVal);
        const u32     eq0    = _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(v0, mv)));
        if (eq0)
            return {int(lsb(u64(eq0))), maxVal};
        const u32 eq1 = _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(v1, mv)));
        return {8 + int(lsb(u64(eq1))), maxVal};
    }
    if (paddedCount == 24)
    {
        const __m256i v0     = _mm256_load_si256(reinterpret_cast<const __m256i*>(scores));
        const __m256i v1     = _mm256_load_si256(reinterpret_cast<const __m256i*>(scores + 8));
        const __m256i v2     = _mm256_load_si256(reinterpret_cast<const __m256i*>(scores + 16));
        const i32     maxVal = hmax_epi32(_mm256_max_epi32(_mm256_max_epi32(v0, v1), v2));
        const __m256i mv     = _mm256_set1_epi32(maxVal);
        const u32     eq0    = _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(v0, mv)));
        if (eq0)
            return {int(lsb(u64(eq0))), maxVal};
        const u32 eq1 = _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(v1, mv)));
        if (eq1)
            return {8 + int(lsb(u64(eq1))), maxVal};
        const u32 eq2 = _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(v2, mv)));
        return {16 + int(lsb(u64(eq2))), maxVal};
    }
    if (paddedCount == 32)
    {
        const __m256i v0     = _mm256_load_si256(reinterpret_cast<const __m256i*>(scores));
        const __m256i v1     = _mm256_load_si256(reinterpret_cast<const __m256i*>(scores + 8));
        const __m256i v2     = _mm256_load_si256(reinterpret_cast<const __m256i*>(scores + 16));
        const __m256i v3     = _mm256_load_si256(reinterpret_cast<const __m256i*>(scores + 24));
        const i32     maxVal =
          hmax_epi32(_mm256_max_epi32(_mm256_max_epi32(v0, v1), _mm256_max_epi32(v2, v3)));
        const __m256i mv  = _mm256_set1_epi32(maxVal);
        const u32     eq0 = _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(v0, mv)));
        if (eq0)
            return {int(lsb(u64(eq0))), maxVal};
        const u32 eq1 = _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(v1, mv)));
        if (eq1)
            return {8 + int(lsb(u64(eq1))), maxVal};
        const u32 eq2 = _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(v2, mv)));
        if (eq2)
            return {16 + int(lsb(u64(eq2))), maxVal};
        const u32 eq3 = _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(v3, mv)));
        return {24 + int(lsb(u64(eq3))), maxVal};
    }

    __m256i vmax = _mm256_load_si256(reinterpret_cast<const __m256i*>(scores));
    for (int i = 8; i < paddedCount; i += 8)
        vmax = _mm256_max_epi32(vmax, _mm256_load_si256(reinterpret_cast<const __m256i*>(scores + i)));

    const i32     maxVal = hmax_epi32(vmax);
    const __m256i mv     = _mm256_set1_epi32(maxVal);
    for (int i = 0; i < paddedCount; i += 8)
    {
        const __m256i v = _mm256_load_si256(reinterpret_cast<const __m256i*>(scores + i));
        const u32     eq = _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(v, mv)));
        if (eq)
            return {i + int(lsb(u64(eq))), maxVal};
    }
    assert(false);
    sf_unreachable();
}

#else
constexpr int SIMD_LANES = 1;

sf_always_inline std::pair<int, i32> pick_best_index(const i32* scores, int paddedCount) {
    int bestIdx = 0;
    i32 bestVal = scores[0];
    for (int i = 1; i < paddedCount; ++i)
        if (scores[i] > bestVal)
        {
            bestVal = scores[i];
            bestIdx = i;
        }
    return {bestIdx, bestVal};
}
#endif

}  // namespace


// Constructors of the MovePicker class. As arguments, we pass information
// to decide which class of moves to emit, to help sorting the (presumably)
// good moves first, and how important move ordering is at the current node.

// MovePicker constructor for the main search and for the quiescence search
MovePicker::MovePicker(const Position&              p,
                       Move                         ttm,
                       Depth                        d,
                       const ButterflyHistory*      mh,
                       const LowPlyHistory*         lph,
                       const CapturePieceToHistory* cph,
                       const PieceToHistory**       ch,
                       const SharedHistories*       sh,
                       int                          pl) :
    pos(p),
    mainHistory(mh),
    lowPlyHistory(lph),
    captureHistory(cph),
    continuationHistory(ch),
    sharedHistory(sh),
    ttMove(ttm),
    depth(d),
    ply(pl) {

    first_stage = pos.checkers() ? EVASION : depth > 0 ? GOOD_CAPTURE : QSEARCH;

    stage = ttm && pos.legal(ttm) ? TT : INIT_FIRST_STAGE;
}

// MovePicker constructor for ProbCut: we generate captures with Static Exchange
// Evaluation (SEE) greater than or equal to the given threshold.
MovePicker::MovePicker(const Position& p, Move ttm, int th, const CapturePieceToHistory* cph) :
    pos(p),
    captureHistory(cph),
    ttMove(ttm),
    threshold(th) {

    assert(!pos.checkers());

    first_stage = PROBCUT;
    stage       = ttm && pos.capture_stage(ttm) && pos.legal(ttm) ? TT : INIT_FIRST_STAGE;
}

// Assigns a numerical value to each move in a list, used for lazy best-move selection.
template<GenType Type>
void MovePicker::generate_and_score() {

    static_assert(Type == CAPTURES || Type == QUIETS || Type == EVASIONS, "Wrong type");

    const Color us = pos.side_to_move();

    [[maybe_unused]] Bitboard threatByLesser[KING + 1];
    if constexpr (Type == QUIETS)
    {
        threatByLesser[PAWN]   = 0;
        threatByLesser[KNIGHT] = threatByLesser[BISHOP] = pos.threats_by(PAWN);
        threatByLesser[ROOK] =
          pos.threats_by(KNIGHT) | pos.threats_by(BISHOP) | threatByLesser[KNIGHT];
        threatByLesser[QUEEN] = pos.threats_by(ROOK) | threatByLesser[ROOK];
        threatByLesser[KING]  = 0;
    }

    // Generate directly into moves[], avoiding a temporary MoveList copy.
    Move* const end = generate<Type>(pos, moves);
    count           = int(end - moves);

    [[maybe_unused]] const Bitboard threats =
      Type == CAPTURES && count ? pos.threats_by(ALL_PIECES) : 0;

    const auto* mainHist = Type != CAPTURES ? &(*mainHistory)[us] : nullptr;
    const auto* pawnHist = Type == QUIETS ? &sharedHistory->pawn_entry(pos) : nullptr;
    const auto* ch0      = Type != CAPTURES ? continuationHistory[0] : nullptr;
    const auto* ch1      = Type == QUIETS ? continuationHistory[1] : nullptr;
    const auto* ch2      = Type == QUIETS ? continuationHistory[2] : nullptr;
    const auto* ch3      = Type == QUIETS ? continuationHistory[3] : nullptr;
    const auto* ch5      = Type == QUIETS ? continuationHistory[5] : nullptr;


    int rem = 0;
    for (int i = 0; i < count; ++i)
    {
        const Move m = moves[i];
        if (m == ttMove)
        {
            scores[i] = SCORE_MIN;
            continue;
        }
        ++rem;

        const Square    from          = m.from_sq();
        const Square    to            = m.to_sq();
        const Piece     pc            = pos.moved_piece(m);
        const PieceType pt            = type_of(pc);
        const Piece     capturedPiece = pos.piece_on(to);

        if constexpr (Type == CAPTURES)
            scores[i] = (*captureHistory)[pc][to][bool(threats & to)][type_of(capturedPiece)]
                      + 7 * PieceValue[capturedPiece];

        else if constexpr (Type == QUIETS)
        {
            int value = 2 * (*mainHist)[m.raw()];
            value += 2 * (*pawnHist)[pc][to];
            value += (*ch0)[pc][to];
            value += (*ch1)[pc][to];
            value += (*ch2)[pc][to];
            value += (*ch3)[pc][to];
            value += (*ch5)[pc][to];

            int v = 20 * (bool(threatByLesser[pt] & from) - bool(threatByLesser[pt] & to));
            value += PieceValue[pt] * v;

            if ((pos.check_squares(pt) & to) && pos.see_ge(m, -75))
                value += 16384;

            scores[i] = value;
        }

        else  // Type == EVASIONS
        {
            if (pos.capture_stage(m))
                scores[i] = PieceValue[capturedPiece] + (1 << 28);
            else
                scores[i] = (*mainHist)[m.raw()] + (*ch0)[pc][to];
        }
    }

    if constexpr (Type == QUIETS)
        if (ply < LOW_PLY_HISTORY_SIZE)
        {
            const auto& lph = (*lowPlyHistory)[ply];
            for (int i = 0; i < count; ++i)
                if (scores[i] != SCORE_MIN)
                    scores[i] += 8 * lph[moves[i].raw()] / (1 + ply);
        }

    remaining   = rem;
    paddedCount = (count + SIMD_LANES - 1) & ~(SIMD_LANES - 1);
    for (int i = count; i < paddedCount; ++i)
        scores[i] = SCORE_MIN;
}

// This is the most important method of the MovePicker class. We emit one
// new legal move on every call until there are no more moves left,
// picking the move with the highest score from a list of generated moves.
Move MovePicker::next_move() {

    constexpr int goodQuietThreshold = -14000;
dispatch:
    switch (stage)
    {

    case TT :
        stage = INIT_FIRST_STAGE;
        return ttMove;

    case INIT_FIRST_STAGE :
        badCapCount = badCapIdx = 0;

        if (first_stage == EVASION)
            generate_and_score<EVASIONS>();
        else
            generate_and_score<CAPTURES>();

        stage = first_stage;
        goto dispatch;

    case GOOD_CAPTURE :
        while (remaining > 0)
        {
            const auto [idx, val] = pick_best_index(scores, paddedCount);
            scores[idx]           = SCORE_MIN;
            --remaining;
            const Move move = moves[idx];
            if (pos.see_ge(move, -val / 18))
                return move;
            badCaptures[badCapCount++] = move;
        }

        if (!skipQuiets)
        {
            generate_and_score<QUIETS>();
            stage = GOOD_QUIET;
            [[fallthrough]];

        case GOOD_QUIET :
            if (remaining > 0)
            {
                const auto [idx, val] = pick_best_index(scores, paddedCount);
                if (val > goodQuietThreshold)
                {
                    scores[idx] = SCORE_MIN;
                    --remaining;
                    return moves[idx];
                }
                if (val < -3560 * depth)
                    remaining = 0;
            }
        }
        else
            count = 0;

        badCapIdx   = 0;
        badQuietIdx = 0;
        stage       = BAD_CAPTURES;
        [[fallthrough]];

    case BAD_CAPTURES :
        if (badCapIdx < badCapCount)
            return badCaptures[badCapIdx++];

        if (skipQuiets)
            return Move::none();

        stage = BAD_QUIETS;
        [[fallthrough]];

    case BAD_QUIETS :
        if (remaining > 0)
        {
            const auto [idx, val] = pick_best_index(scores, paddedCount);
            if (val >= -3560 * depth)
            {
                scores[idx] = SCORE_MIN;
                --remaining;
                return moves[idx];
            }
            remaining = 0;
        }
        while (badQuietIdx < count)
        {
            const int i = badQuietIdx++;
            if (scores[i] != SCORE_MIN)
                return moves[i];
        }
        return Move::none();

    case QSEARCH :
    case EVASION :
        if (remaining > 0)
        {
            const auto [idx, val] = pick_best_index(scores, paddedCount);
            scores[idx]           = SCORE_MIN;
            --remaining;
            return moves[idx];
        }
        return Move::none();

    case PROBCUT :
        while (remaining > 0)
        {
            const auto [idx, val] = pick_best_index(scores, paddedCount);
            scores[idx]           = SCORE_MIN;
            --remaining;
            if (pos.see_ge(moves[idx], threshold))
                return moves[idx];
        }
        return Move::none();

    default :
        assert(false);
        sf_unreachable();
    }
}

void MovePicker::skip_quiet_moves() {
    skipQuiets = true;
    if (stage == GOOD_QUIET)
    {
        count       = 0;
        remaining   = 0;
        badCapIdx   = 0;
        badQuietIdx = 0;
        stage       = BAD_CAPTURES;
    }
    else if (stage == BAD_QUIETS)
    {
        remaining   = 0;
        badQuietIdx = count;
    }
}

}  // namespace Stockfish
