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

// Input features and network structure used in NNUE evaluation function

#ifndef NNUE_ARCHITECTURE_H_INCLUDED
#define NNUE_ARCHITECTURE_H_INCLUDED

#include <cstdint>
#include <iosfwd>

#include "features/k32h3.h"
#include "features/full_threats.h"
#include "features/pp_3wide.h"
#include "layers/affine_transform.h"
#include "layers/affine_transform_sparse_input.h"
#include "layers/clipped_relu.h"
#include "layers/sqr_clipped_relu.h"
#include "nnue_common.h"
#include "nnz_helper.h"

namespace Stockfish::Eval::NNUE {

// Input features used in evaluation function
using ThreatFeatureSet = Features::FullThreats;
using PairFeatureSet   = Features::PP_3Wide;
using PSQFeatureSet    = Features::K32H3;

// Number of input feature dimensions after conversion
constexpr IndexType L1 = 1024;
constexpr int       L2 = 32;
constexpr int       L3 = 32;

constexpr IndexType RawLayerStacks = 192;
constexpr IndexType LayerStacks    = RawLayerStacks;

struct NetworkArchitecture {
    static constexpr IndexType TransformedFeatureDimensions = L1;
    static constexpr int       FC_0_OUTPUTS                 = L2;
    static constexpr int       FC_1_OUTPUTS                 = L3;

    Layers::AffineTransformSparseInput<TransformedFeatureDimensions, FC_0_OUTPUTS> fc_0;
    Layers::SqrClippedReLU<FC_0_OUTPUTS, WeightScaleBits + 1>                      ac_sqr_0;
    Layers::ClippedReLU<FC_0_OUTPUTS, WeightScaleBits + 1>                         ac_0;
    Layers::AffineTransform<FC_0_OUTPUTS * 2, FC_1_OUTPUTS>                        fc_1;
    Layers::SqrClippedReLU<FC_1_OUTPUTS, WeightScaleBits>                          ac_sqr_1;
    Layers::ClippedReLU<FC_1_OUTPUTS, WeightScaleBits>                             ac_1;
    Layers::AffineTransform<FC_0_OUTPUTS * 2 + FC_1_OUTPUTS * 2, 1>                fc_2;

    // Hash value embedded in the evaluation file
    static constexpr u32 get_hash_value() {
        // input slice hash
        u32 hashValue = 0xEC42E90Du;
        hashValue ^= TransformedFeatureDimensions * 2;

        hashValue = decltype(fc_0)::get_hash_value(hashValue);
        // TODO: consider including hash value of ac_sqr_0 in the overall hash value.
        // For now omitted on purpose because hash value is not written by trainer (yet)
        hashValue = decltype(ac_0)::get_hash_value(hashValue);
        hashValue = decltype(fc_1)::get_hash_value(hashValue);
        hashValue = decltype(ac_1)::get_hash_value(hashValue);
        hashValue = decltype(fc_2)::get_hash_value(hashValue);

        return hashValue;
    }

    // Read network parameters
    bool read_parameters(std::istream& stream) {
        return fc_0.read_parameters(stream) && ac_0.read_parameters(stream)
            && fc_1.read_parameters(stream) && ac_1.read_parameters(stream)
            && fc_2.read_parameters(stream);
    }

    // Write network parameters
    bool write_parameters(std::ostream& stream) const {
        return fc_0.write_parameters(stream) && ac_0.write_parameters(stream)
            && fc_1.write_parameters(stream) && ac_1.write_parameters(stream)
            && fc_2.write_parameters(stream);
    }

    i32 propagate(const TransformedFeatureType* transformedFeatures,
                  const NNZInfo<L1>&            nnzInfo,
                  u64*                          outPolytope = nullptr) const {
        struct alignas(CacheLineSize) Buffer {
            alignas(CacheLineSize) typename decltype(fc_0)::OutputBuffer fc_0_out;
            alignas(CacheLineSize) typename decltype(ac_sqr_0)::OutputType
              concat_buffer[ceil_to_multiple<IndexType>(FC_0_OUTPUTS * 2 + FC_1_OUTPUTS * 2, 32)];
            alignas(CacheLineSize) typename decltype(fc_1)::OutputBuffer fc_1_out;
            alignas(CacheLineSize) typename decltype(fc_2)::OutputBuffer fc_2_out;
        };

        Buffer buffer;

        fc_0.propagate(transformedFeatures, buffer.fc_0_out, nnzInfo);
#if defined(USE_PAIR_ACTIVATIONS)
        ac_sqr_0.propagate_pair(buffer.fc_0_out, buffer.concat_buffer,
                                buffer.concat_buffer + FC_0_OUTPUTS);
#else
        ac_sqr_0.propagate(buffer.fc_0_out, buffer.concat_buffer);
        ac_0.propagate(buffer.fc_0_out, buffer.concat_buffer + FC_0_OUTPUTS);
#endif

        fc_1.propagate(buffer.concat_buffer, buffer.fc_1_out);
#if defined(USE_PAIR_ACTIVATIONS)
        ac_sqr_1.propagate_pair(buffer.fc_1_out, buffer.concat_buffer + FC_0_OUTPUTS * 2,
                                buffer.concat_buffer + FC_0_OUTPUTS * 2 + FC_1_OUTPUTS);
#else
        ac_sqr_1.propagate(buffer.fc_1_out, buffer.concat_buffer + FC_0_OUTPUTS * 2);
        ac_1.propagate(buffer.fc_1_out, buffer.concat_buffer + FC_0_OUTPUTS * 2 + FC_1_OUTPUTS);
#endif

        fc_2.propagate(buffer.concat_buffer, buffer.fc_2_out);
        if (outPolytope)
        {
            static_assert(FC_0_OUTPUTS == 32 && FC_1_OUTPUTS == 32);
            const auto* p0 = buffer.concat_buffer + FC_0_OUTPUTS;
            const auto* p1 = buffer.concat_buffer + FC_0_OUTPUTS * 2 + FC_1_OUTPUTS;
#if defined(USE_AVX512) && defined(__AVX512BW__) && defined(__AVX512VL__)
            const __m256i z = _mm256_setzero_si256();
            u32 m0 = _mm256_cmpgt_epi8_mask(_mm256_load_si256(reinterpret_cast<const __m256i*>(p0)), z);
            u32 m1 = _mm256_cmpgt_epi8_mask(_mm256_load_si256(reinterpret_cast<const __m256i*>(p1)), z);
#elif defined(USE_AVX2)
            const __m256i z = _mm256_setzero_si256();
            u32 m0 = u32(_mm256_movemask_epi8(_mm256_cmpgt_epi8(_mm256_load_si256(reinterpret_cast<const __m256i*>(p0)), z)));
            u32 m1 = u32(_mm256_movemask_epi8(_mm256_cmpgt_epi8(_mm256_load_si256(reinterpret_cast<const __m256i*>(p1)), z)));
#elif defined(USE_SSE2)
            const __m128i z = _mm_setzero_si128();
            u32 m0 = u32(_mm_movemask_epi8(_mm_cmpgt_epi8(_mm_load_si128(reinterpret_cast<const __m128i*>(p0)), z)))
                   | (u32(_mm_movemask_epi8(_mm_cmpgt_epi8(_mm_load_si128(reinterpret_cast<const __m128i*>(p0 + 16)), z))) << 16);
            u32 m1 = u32(_mm_movemask_epi8(_mm_cmpgt_epi8(_mm_load_si128(reinterpret_cast<const __m128i*>(p1)), z)))
                   | (u32(_mm_movemask_epi8(_mm_cmpgt_epi8(_mm_load_si128(reinterpret_cast<const __m128i*>(p1 + 16)), z))) << 16);
#else
            u32 m0 = 0, m1 = 0;
            for (int i = 0; i < FC_0_OUTPUTS; ++i)
            {
                m0 |= u32(p0[i] > 0) << i;
                m1 |= u32(p1[i] > 0) << i;
            }
#endif
#if defined(USE_PAIR_ACTIVATIONS)
            auto unperm = [](u32 m) -> u32 {
    #if defined(USE_AVX512)
                return (m & 0x0000000Fu) | ((m & 0x00000F00u) >> 4) | ((m & 0x000F0000u) >> 8)
                     | ((m & 0x0F000000u) >> 12) | ((m & 0x000000F0u) << 12)
                     | ((m & 0x0000F000u) << 8) | ((m & 0x00F00000u) << 4) | (m & 0xF0000000u);
    #elif defined(USE_AVX2)
                return (m & 0x0000000Fu) | ((m & 0x000F0000u) >> 12) | ((m & 0x000000F0u) << 4)
                     | ((m & 0x00F00000u) >> 8) | ((m & 0x00000F00u) << 8)
                     | ((m & 0x0F000000u) >> 4) | ((m & 0x0000F000u) << 12) | (m & 0xF0000000u);
    #endif
            };
            m0 = unperm(m0);
            m1 = unperm(m1);
#endif
            *outPolytope = u64(m1) | (u64((m0 ^ (m0 >> 16)) & 0xFFFFu) << 32);
        }

        static_assert(FC_0_OUTPUTS >= 2);
        i32 fwdOut = buffer.fc_2_out[0];
        i32 skip_0 = buffer.fc_0_out[FC_0_OUTPUTS - 2] - buffer.fc_0_out[FC_0_OUTPUTS - 1];
        fwdOut += skip_0;

        // fwdOut is such that 1.0 is equal to HiddenOneVal*(1<<WeightScaleBits)*2 in
        // quantized form, but we want 1.0 to be equal to 600
        // to make overflow impossible we cast to int64_t
        constexpr i64 multiplier = 600;
        constexpr i64 denominator =
          static_cast<i64>(HiddenOneVal) * static_cast<i64>(1U << WeightScaleBits) * 2;

        i32 outputValue = static_cast<i32>((static_cast<i64>(fwdOut) * multiplier) / denominator);
        return outputValue;
    }

    usize get_content_hash() const {
        usize h = 0;
        hash_combine(h, fc_0.get_content_hash());
        hash_combine(h, ac_sqr_0.get_content_hash());
        hash_combine(h, ac_0.get_content_hash());
        hash_combine(h, fc_1.get_content_hash());
        // hash_combine(h, ac_sqr_1.get_content_hash()); TODO
        hash_combine(h, ac_1.get_content_hash());
        hash_combine(h, fc_2.get_content_hash());
        hash_combine(h, get_hash_value());
        return h;
    }
};

}  // namespace Stockfish::Eval::NNUE

template<>
struct std::hash<Stockfish::Eval::NNUE::NetworkArchitecture> {
    Stockfish::usize
    operator()(const Stockfish::Eval::NNUE::NetworkArchitecture& arch) const noexcept {
        return arch.get_content_hash();
    }
};

#endif  // #ifndef NNUE_ARCHITECTURE_H_INCLUDED
