// Copyright (c) UlteSoft. Licensed under the APL-2.0 License. See LICENSE.
#pragma once
#ifndef UWVM_MODULE
# include <array>
# include <bit>
# include <cstddef>
# include <cstdint>
# include <cstring>
# include <span>
# if defined(__linux__) && (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__) && __STDC_HOSTED__
#  include <immintrin.h>
# endif
# include "instruction.h"
# include "software_x86.h"
#endif
#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif

UWVM_MODULE_EXPORT namespace uwvm2::extension::memtag
{
    inline constexpr unsigned allocation_gap_bytes{64u};

    /// @brief Compare disjoint, inclusive granule ranges on one backing memory.
    /// Adjacent granules have zero bytes between them. Subtraction in address
    /// order also handles the largest index without endpoint wraparound.
    [[nodiscard]] inline constexpr bool allocations_near(::std::uint64_t first_a, ::std::uint64_t last_a,
                                                         ::std::uint64_t first_b, ::std::uint64_t last_b) noexcept
    {
        constexpr auto distance{1u + allocation_gap_bytes / granule_size};
        if (first_a > last_a || first_b > last_b) { return false; }
        if (last_a < first_b) { return first_b - last_a <= distance; }
        return last_b < first_a && first_a - last_b <= distance;
    }

    /// @brief Visit exactly those external granules whose intervening gap
    /// does not exceed the exclusion radius. The caller validates the range
    /// and supplies its backing owner's actual granule count.
    template<typename Visitor>
    [[nodiscard]] inline constexpr bool visit_allocation_neighbors(
        ::std::uint64_t first, ::std::uint64_t last, ::std::uint64_t count, Visitor&& visit) noexcept
    {
        if (last >= count || first > last) { return false; }
        constexpr unsigned reach{1u + allocation_gap_bytes / granule_size};
        for (unsigned d{1u}; d <= reach; ++d)
        {
            if (first >= d && !visit(first - d)) { return false; }
            if (d < count - last && !visit(last + d)) { return false; }
        }
        return true;
    }

    enum class tag_selection { selected, retry_entropy, no_color };

    /// @brief Select uniformly over legal allocation tags using one uniform
    /// 16-bit entropy word. The caller supplies exclusions from the same locked
    /// owner snapshot in which the reservation or allocation will be published.
    class allocation_neighborhood
    {
        static constexpr unsigned full_palette{0xfffeu};
        // Only the low sixteen bits may be set. A native integer lets the
        // inner directory scan clear one indexed bit without rotating a
        // sixteen-bit constant and widening the result on each visit.
        unsigned available_{full_palette};

        // Two independent four-bit colors per entry (32-bit entries avoid 16-bit
        // operand-size prefixes and let BMI2/SWAR tree-OR loads execute in parallel).
        static constexpr auto pair_exclusions_ = []() constexpr noexcept
        {
            ::std::array<::std::uint32_t,256> masks{};
            for(unsigned pair{}; pair < masks.size(); ++pair)
            { masks[pair]=static_cast<::std::uint32_t>((1u << (pair & 15u)) | (1u << (pair >> 4u))); }
            return masks;
        }();

        [[nodiscard,gnu::always_inline]] static constexpr unsigned pair_exclusions(unsigned a, unsigned b) noexcept
        { return pair_exclusions_[(a & 15u) | ((b & 15u) << 4u)]; }

        [[nodiscard,gnu::always_inline]] static constexpr ::std::uint32_t first_four(::std::span<::std::uint8_t const,5> side) noexcept
        {
            if consteval
            {
                return ::std::bit_cast<::std::uint32_t>(::std::array{side[0],side[1],side[2],side[3]});
            }
            ::std::uint32_t v{};
            ::std::memcpy(&v, side.data(), sizeof(v));
            return v;
        }

        [[nodiscard,gnu::always_inline]] static constexpr unsigned four_exclusions(::std::uint32_t bytes) noexcept
        {
            // Pack adjacent tag nibbles into two table indices. Reversing byte
            // order only permutes the same four colors.
            auto const pairs{(bytes & 0x000f000fu) | ((bytes >> 4u) & 0x00f000f0u)};
            return static_cast<unsigned>(pair_exclusions_[pairs & 255u]) |
                   static_cast<unsigned>(pair_exclusions_[pairs >> 16u]);
        }

        // Each entry holds eight three-bit positions and a population in its top byte.
        static constexpr auto byte_entries_ = []() constexpr noexcept
        {
            ::std::array<::std::uint32_t,256> positions{};
            for(unsigned byte{}; byte < positions.size(); ++byte)
            {
                unsigned shift{};
                for(unsigned bit{}; bit != 8u; ++bit)
                {
                    if(byte & (1u << bit)) { positions[byte] |= bit << shift; shift += 3u; }
                }
                positions[byte] |= static_cast<::std::uint32_t>(::std::popcount(byte)) << 24u;
            }
            return positions;
        }();

        [[nodiscard,gnu::always_inline]] static constexpr unsigned byte_position(::std::uint32_t entry, unsigned rank) noexcept
        { return (entry >> (3u * rank)) & 7u; }

        // Zero is permanently excluded, leaving at most fifteen legal colors.
        static constexpr auto rejection_threshold_ = []() constexpr noexcept
        {
            ::std::array<::std::uint8_t,16> thresholds{};
            for(unsigned count{1}; count < thresholds.size(); ++count)
            { thresholds[count] = static_cast<::std::uint8_t>(65536u % count); }
            return thresholds;
        }();

        [[nodiscard,gnu::always_inline]] static constexpr tag_selection choose_rank(::std::uint16_t entropy, unsigned total, unsigned& rank) noexcept
        {
            if (!total) [[unlikely]] { return tag_selection::no_color; }
            ::std::uint32_t const product{static_cast<::std::uint32_t>(entropy) * total};
            unsigned const low{product & 0xffffu};
            // Max(65536 % total) for total in [1..15] is 9 (total=11), so 99.985% skip the table load.
            if (low < 10u) [[unlikely]]
            {
                if (low < rejection_threshold_[total]) { return tag_selection::retry_entropy; }
            }
            rank = product >> 16u;
            return tag_selection::selected;
        }

        static constexpr unsigned retry_draw{16u}, no_color{17u};

#if defined(__linux__) && (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__) && __STDC_HOSTED__
        // Pass the selected nibble across the target-feature boundary in a
        // register. The two other results lie outside the issued range 1..15.
        [[nodiscard,gnu::target("bmi2,popcnt")]] static inline unsigned select_bmi2(
            unsigned mask, ::std::uint16_t entropy) noexcept
        {
            unsigned rank{};
            auto const status{choose_rank(entropy,static_cast<unsigned>(__builtin_popcount(mask)),rank)};
            if(status != tag_selection::selected)
            { return status == tag_selection::retry_entropy ? retry_draw : no_color; }
            return static_cast<unsigned>(::std::countr_zero(_pdep_u32(1u << rank,mask)));
        }
        [[nodiscard,gnu::target("bmi2,popcnt")]] static inline bool select_bmi2_fast(
            unsigned mask, ::std::uint16_t entropy, ::std::uint8_t& out) noexcept
        {
            if(mask == full_palette)
            {
                ::std::uint32_t const product{static_cast<::std::uint32_t>(entropy) * 15u};
                if((product & 0xffffu) == 0u) [[unlikely]] { return false; }
                out = static_cast<::std::uint8_t>((product >> 16u) + 1u);
                return true;
            }
            if(!mask) [[unlikely]] { return false; }
            unsigned const total{static_cast<unsigned>(__builtin_popcount(mask))};
            ::std::uint32_t const product{static_cast<::std::uint32_t>(entropy) * total};
            unsigned const low{product & 0xffffu};
            if(low < 10u) [[unlikely]]
            {
                if(low < rejection_threshold_[total]) { return false; }
            }
            unsigned const rank{product >> 16u};
            out = static_cast<::std::uint8_t>(__builtin_ctz(_pdep_u32(1u << rank, mask)));
            return true;
        }
#endif
#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
        [[nodiscard,gnu::always_inline,gnu::target("bmi2,popcnt")]] static inline unsigned forbid_one_granule_bmi2_inline(
            ::std::uint64_t w0, ::std::uint32_t w1) noexcept
        {
            // w0 holds bytes [-5, -4, -3, -2, -1, 0, +1, +2]; w1 holds [+2, +3, +4, +5].
            // Every backing shadow / reserved_colors byte is in [0..15] and byte 5 (center) is 0.
            // w | (w >> 4) packs adjacent nibble pairs into even bytes with zero 64-bit mask constants.
            auto const p0{w0 | (w0 >> 4u)};
            auto const p1{w1 | (w1 >> 4u)};
            unsigned const i0{static_cast<unsigned>(p0 & 0xffu)};
            unsigned const i1{static_cast<unsigned>((p0 >> 16u) & 0xffu)};
            unsigned const i2{static_cast<unsigned>(((p0 >> 32u) & 0x0fu) | ((w1 >> 20u) & 0xf0u))};
            unsigned const i3{static_cast<unsigned>((p0 >> 48u) & 0xffu)};
            unsigned const i4{static_cast<unsigned>((p1 >> 8u) & 0xffu)};
            unsigned const e0{pair_exclusions_[i0]};
            unsigned const e1{pair_exclusions_[i1]};
            unsigned const e2{pair_exclusions_[i2]};
            unsigned const e3{pair_exclusions_[i3]};
            unsigned const e4{pair_exclusions_[i4]};
            return ((e0 | e1) | (e2 | e3)) | e4;
        }
        [[nodiscard,gnu::target("bmi2,popcnt")]] static inline unsigned forbid_one_granule_bmi2(
            ::std::uint64_t w0, ::std::uint32_t w1) noexcept
        {
            return forbid_one_granule_bmi2_inline(w0, w1);
        }
#endif

    public:
        constexpr explicit allocation_neighborhood(address_width, bool = false) noexcept {}

        constexpr void forbid(::std::uint8_t tag) noexcept
        { available_ &= ~(1u << (tag & 15u)); }

        [[gnu::always_inline]] constexpr void forbid_mask(unsigned mask) noexcept
        { available_ &= ~mask; }

#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
        [[gnu::always_inline,gnu::target("bmi2,popcnt")]] inline void forbid_one_granule_neighbors_bmi2(
            ::std::uint8_t const* center) noexcept
        {
            ::std::uint64_t w0{};
            ::std::uint32_t w1{};
            ::std::memcpy(&w0, center - 5u, sizeof(w0));
            ::std::memcpy(&w1, center + 2u, sizeof(w1));
            if((w0 | static_cast<::std::uint64_t>(w1)) == 0u) { return; }
            available_ &= ~forbid_one_granule_bmi2_inline(w0, w1);
        }
        // Specialized 2-granule neighbor exclusion (center[0]==0 && center[1]==0):
        // w0 at center-5 covers [-5,-4,-3,-2,-1, 0, +1, +2]; w1 at center+3 covers [+3,+4,+5,+6].
        [[gnu::always_inline,gnu::target("bmi2,popcnt")]] inline void forbid_two_granule_neighbors_bmi2(
            ::std::uint8_t const* center) noexcept
        {
            ::std::uint64_t w0{};
            ::std::uint32_t w1{};
            ::std::memcpy(&w0, center - 5u, sizeof(w0));
            ::std::memcpy(&w1, center + 3u, sizeof(w1));
            if((w0 | static_cast<::std::uint64_t>(w1)) == 0u) { return; }
            auto const p0{w0 | (w0 >> 4u)};
            auto const p1{w1 | (w1 >> 4u)};
            unsigned const i0{static_cast<unsigned>(p0 & 0xffu)};
            unsigned const i1{static_cast<unsigned>((p0 >> 16u) & 0xffu)};
            unsigned const i2{static_cast<unsigned>(((w0 >> 32u) & 0x0fu) | ((w0 >> 52u) & 0xf0u))};
            unsigned const i3{static_cast<unsigned>(p1 & 0xffu)};
            unsigned const i4{static_cast<unsigned>((p1 >> 16u) & 0xffu)};
            available_ &= ~(((pair_exclusions_[i0] | pair_exclusions_[i1]) |
                             (pair_exclusions_[i2] | pair_exclusions_[i3])) |
                            pair_exclusions_[i4]);
        }
        // Active shadow[i] and reserved_colors[i] are strictly disjoint (at least one
        // is always zero per granule), so bitwise OR merges both 10-granule windows
        // into a single BMI2 exclusion pass (halving pext + table loads).
        [[gnu::always_inline,gnu::target("bmi2,popcnt")]] inline void forbid_one_granule_neighbors_combined_bmi2(
            ::std::uint8_t const* center, ::std::uint8_t const* reserved_center) noexcept
        {
            ::std::uint64_t w0{};
            ::std::uint32_t w1{};
            ::std::memcpy(&w0, center - 5u, sizeof(w0));
            ::std::memcpy(&w1, center + 2u, sizeof(w1));
            if(reserved_center != nullptr)
            {
                ::std::uint64_t r0{};
                ::std::uint32_t r1{};
                ::std::memcpy(&r0, reserved_center - 5u, sizeof(r0));
                ::std::memcpy(&r1, reserved_center + 2u, sizeof(r1));
                w0 |= r0;
                w1 |= r1;
            }
            if((w0 | static_cast<::std::uint64_t>(w1)) == 0u) { return; }
            available_ &= ~forbid_one_granule_bmi2_inline(w0, w1);
        }
#endif

        template<bool UseBmi2 = false>
        [[gnu::always_inline]] constexpr void forbid_one_granule_neighbors_combined(
            ::std::uint8_t const* center, ::std::uint8_t const* reserved_center) noexcept
        {
            if consteval
            {
                if(reserved_center != nullptr) { forbid_one_granule_neighbors<false>(reserved_center); }
                forbid_one_granule_neighbors<false>(center);
                return;
            }
            if constexpr(::std::endian::native != ::std::endian::little)
            {
                if(reserved_center != nullptr) { forbid_one_granule_neighbors<false>(reserved_center); }
                forbid_one_granule_neighbors<false>(center);
                return;
            }
            ::std::uint64_t w0{};
            ::std::uint32_t w1{};
            ::std::memcpy(&w0, center - 5u, sizeof(w0));
            ::std::memcpy(&w1, center + 2u, sizeof(w1));
            if(reserved_center != nullptr)
            {
                ::std::uint64_t r0{};
                ::std::uint32_t r1{};
                ::std::memcpy(&r0, reserved_center - 5u, sizeof(r0));
                ::std::memcpy(&r1, reserved_center + 2u, sizeof(r1));
                w0 |= r0;
                w1 |= r1;
            }
            if((w0 | static_cast<::std::uint64_t>(w1)) == 0u) { return; }
#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
            if constexpr(UseBmi2)
            {
                available_ &= ~forbid_one_granule_bmi2(w0, w1);
                return;
            }
#endif
            auto const a{static_cast<::std::uint32_t>(w0)};
            auto const left_tail{static_cast<unsigned>((w0 >> 32u) & 0xffu)};
            auto const b{static_cast<::std::uint32_t>((w0 >> 48u) | (static_cast<::std::uint64_t>(w1) << 8u))};
            auto const right_tail{static_cast<unsigned>(w1 >> 24u)};
            unsigned const excluded{(a && b ? four_exclusions(a) | four_exclusions(b) : four_exclusions(a | b)) |
                                    pair_exclusions(left_tail, right_tail)};
            available_ &= ~excluded;
        }

        template<bool UseBmi2 = false>
        [[gnu::always_inline]] constexpr void forbid_one_granule_neighbors(::std::uint8_t const* center) noexcept
        {
            if consteval
            {
                forbid_tags(::std::span<::std::uint8_t const, 5u>{center - 5u, 5u},
                            ::std::span<::std::uint8_t const, 5u>{center + 1u, 5u});
                return;
            }
            ::std::uint64_t w0{};
            ::std::uint32_t w1{};
            ::std::memcpy(&w0, center - 5u, sizeof(w0));
            ::std::memcpy(&w1, center + 2u, sizeof(w1));
            if((w0 | static_cast<::std::uint64_t>(w1)) == 0u) { return; }
#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
            if constexpr(UseBmi2)
            {
                available_ &= ~forbid_one_granule_bmi2(w0, w1);
                return;
            }
#endif
            auto const a{static_cast<::std::uint32_t>(w0)};
            auto const left_tail{static_cast<unsigned>(center[-1])};
            auto const b{first_four(::std::span<::std::uint8_t const, 5u>{center + 1u, 5u})};
            auto const right_tail{static_cast<unsigned>(center[5])};
            unsigned const excluded{(a && b ? four_exclusions(a) | four_exclusions(b) : four_exclusions(a | b)) |
                                    pair_exclusions(left_tail, right_tail)};
            available_ &= ~excluded;
        }

        template<::std::size_t Left, ::std::size_t Right=0>
        [[gnu::always_inline]] constexpr void forbid_tags(::std::span<::std::uint8_t const,Left> left,
                                                         ::std::span<::std::uint8_t const,Right> right={}) noexcept
        {
            unsigned excluded{};
            if constexpr(Left == 5u && Right == 5u)
            {
                auto const a{first_four(left)}, b{first_four(right)};
                auto const left_tail{left[4]}, right_tail{right[4]};
                if((a | b | left_tail | right_tail) == 0u) { return; }
                excluded = four_exclusions(a) | four_exclusions(b) | pair_exclusions(left_tail, right_tail);
            }
            else
            {
                for(auto tag : left) { excluded |= 1u << tag_class(tag); }
                for(auto tag : right) { excluded |= 1u << tag_class(tag); }
            }
            available_ &= ~excluded;
        }

        [[nodiscard]] static constexpr unsigned tag_class(unsigned tag) noexcept { return tag & 15u; }
        [[nodiscard]] constexpr bool empty() const noexcept { return !available_; }

        [[nodiscard]] constexpr bool prefer(allocation_neighborhood const& subset) noexcept
        {
            auto const intersection{available_ & subset.available_};
            if(!intersection) { return false; }
            available_=intersection;
            return true;
        }

        [[nodiscard]] constexpr bool prefer_least_used(::std::span<::std::uint64_t const> counts) noexcept
        {
            if(counts.size()<16u) { return false; }
            ::std::uint16_t preferred{};
            ::std::uint64_t least{UINT64_MAX};
            for(unsigned bits{available_}; bits; bits &= bits-1u)
            {
                auto const bit{static_cast<unsigned>(::std::countr_zero(bits))};
                if(counts[bit]<least) { preferred=0; least=counts[bit]; }
                if(counts[bit]==least) { preferred |= static_cast<::std::uint16_t>(1u << bit); }
            }
            available_=preferred;
            return true;
        }

    private:
        // Keep the palette and the selected value in scalar arguments and
        // returns across both the CPU dispatch and the target-specific leaf.
        template<bool UseBmi2 = false>
        [[nodiscard,gnu::always_inline]] static constexpr unsigned draw(unsigned mask, ::std::uint16_t entropy) noexcept
        {
            if(mask == full_palette)
            {
                // A contiguous palette needs only the existing uniform rank.
                unsigned rank{};
                return choose_rank(entropy,15u,rank) == tag_selection::selected ? rank+1u : retry_draw;
            }
#if defined(__linux__) && (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__) && __STDC_HOSTED__
            if constexpr(UseBmi2)
            {
                if !consteval { return select_bmi2(mask, entropy); }
            }
#endif
#if defined(__linux__) && (defined(__x86_64__) || defined(__i386__)) && defined(__BMI2__) && defined(__POPCNT__) && __STDC_HOSTED__
            if !consteval
            {
                unsigned rank{};
                auto const status{choose_rank(entropy,::std::popcount(mask),rank)};
                if(status != tag_selection::selected)
                { return status == tag_selection::retry_entropy ? retry_draw : no_color; }
                return static_cast<unsigned>(::std::countr_zero(_pdep_u32(1u << rank,mask)));
            }
#endif
            auto const low{byte_entries_[static_cast<::std::uint8_t>(mask)]};
            auto const high{byte_entries_[static_cast<::std::uint8_t>(mask >> 8u)]};
            unsigned const lower_count{low >> 24u};
            unsigned rank{};
            auto const status{choose_rank(entropy, lower_count + (high >> 24u), rank)};
            if(status != tag_selection::selected)
            { return status == tag_selection::retry_entropy ? retry_draw : no_color; }
            bool const upper{rank >= lower_count};
            if(upper) { rank -= lower_count; }
            return (upper ? 8u : 0u) + byte_position(upper ? high : low, rank);
        }

    public:
        template<bool UseBmi2 = false>
        [[nodiscard,gnu::always_inline]] constexpr tag_selection select(::std::uint16_t entropy, ::std::uint8_t& out) const noexcept
        {
            auto const result{draw<UseBmi2>(available_,entropy)};
            if(result >= retry_draw)
            { return result == retry_draw ? tag_selection::retry_entropy : tag_selection::no_color; }
            out=static_cast<::std::uint8_t>(result);
            return tag_selection::selected;
        }
#if defined(__linux__) && (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__) && __STDC_HOSTED__
        template<bool ExpectFull = true>
        [[nodiscard,gnu::always_inline,gnu::target("bmi2,popcnt")]] inline bool select_fast_bmi2(
            ::std::uint16_t entropy, ::std::uint8_t& out) const noexcept
        {
            unsigned const mask{available_};
            if constexpr(ExpectFull)
            {
                if(mask == full_palette)
                {
                    ::std::uint32_t const product{static_cast<::std::uint32_t>(entropy) * 15u};
                    if((product & 0xffffu) == 0u) [[unlikely]] { return false; }
                    out = static_cast<::std::uint8_t>((product >> 16u) + 1u);
                    return true;
                }
            }
            if(!mask) [[unlikely]] { return false; }
            unsigned const total{static_cast<unsigned>(__builtin_popcount(mask))};
            ::std::uint32_t const product{static_cast<::std::uint32_t>(entropy) * total};
            unsigned const low{product & 0xffffu};
            if(low < 10u) [[unlikely]]
            {
                if(low < rejection_threshold_[total]) { return false; }
            }
            unsigned const rank{product >> 16u};
            out = static_cast<::std::uint8_t>(__builtin_ctz(_pdep_u32(1u << rank, mask)));
            return true;
        }
#endif
        template<bool UseBmi2 = false>
        [[nodiscard,gnu::always_inline]] constexpr bool select_fast(::std::uint16_t entropy, ::std::uint8_t& out) const noexcept
        {
#if defined(__linux__) && (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__) && __STDC_HOSTED__
            if constexpr(UseBmi2)
            {
                if !consteval { return select_bmi2_fast(available_, entropy, out); }
            }
#endif
            return select<UseBmi2>(entropy, out) == tag_selection::selected;
        }
    };
}
