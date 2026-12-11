// Copyright (c) UlteSoft. Licensed under the APL-2.0 License. See LICENSE.
#pragma once
#ifndef UWVM_MODULE
# include <concepts>
# include <cstddef>
# include <cstdint>
# include <span>
# include "allocation_neighborhood.h"
# include "managed_allocations.h"
# include "operations.h"
#endif
#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif

UWVM_MODULE_EXPORT namespace uwvm2::extension::memtag
{
    namespace allocation_details
    {
        // All arguments are validated, inclusive linear granule indices. A
        // representable linear memory ends well before UINT64_MAX granules.
        inline constexpr ::std::uint64_t reach{1u + allocation_gap_bytes / granule_size};
        template<typename Visitor>
        inline auto visit_directory(managed_allocations const& directory, ::std::uint64_t first,
                                    ::std::uint64_t last, Visitor&& visitor) noexcept
        {
            return directory.visit_near(first >= reach ? first - reach : 0, last + reach, visitor);
        }

        template<::std::unsigned_integral Address, bool Shared>
        [[nodiscard]] inline bool forbid_backing_neighbors(allocation_neighborhood& colors,
            shadow_view<Address,Shared> const& view, ::std::uint64_t first, ::std::uint64_t last,
            ::std::uint64_t count, access_result& access) noexcept
        {
            if constexpr(!Shared)
            {
                if(last < count)
                {
                    auto const lo{first < reach ? 0u : first-reach};
                    auto const hi{count-1u-last < reach ? count-1u : last+reach};
                    auto const tags{view.private_tag_window(lo,hi)};
                    if(!tags.empty())
                    {
                        auto const left{static_cast<::std::size_t>(first-lo)};
                        auto const right{static_cast<::std::size_t>(hi-last)};
                        // Most allocations have all five neighbors on both sides.
                        // Fixed-size spans let the optimizer unroll the tag reads.
                        if(left == reach && right == reach)
                        {
                            colors.forbid_tags(tags.template first<reach>(),tags.template last<reach>());
                        }
                        else
                        {
                            colors.forbid_tags(tags.first(left),tags.last(right));
                        }
                        // Match the scalar visitation order's final load even
                        // when returning an unactivated reservation or a retry.
                        if(left > right) { access={.address=lo*granule_size,.allocation_tag=tags.front()}; }
                        else if(right) { access={.address=hi*granule_size,.allocation_tag=tags.back()}; }
                        return true;
                    }
                }
            }
            // Shared tags retain individual relaxed atomic loads. A short
            // snapshot reports the first failed load in original probe order.
            return visit_allocation_neighbors(first,last,count,[&](::std::uint64_t index) noexcept
            {
                access=view.load(static_cast<Address>(index*granule_size));
                if(!access) { return false; }
                colors.forbid(access.allocation_tag);
                return true;
            });
        }
    }

    /// @brief Validate a legacy tag write against registered mutable and permanent extents.
    /// Caller holds the backing owner's exclusive tag lease and relocation pin.
    /// Empty, invalid and out-of-bounds writes retain their original kernel validation.
    template<::std::unsigned_integral Address, bool Shared>
    [[nodiscard]] inline bool allows_raw_write(managed_allocations const& directory, bool hardware,
        opcode operation, ::std::span<Address const> arguments, shadow_view<Address,Shared> view,
        ::std::uint8_t random) noexcept
    {
        if(directory.empty() || arguments[1] == 0) { return true; }
        auto const proof{view.bounds(arguments[0], 0, arguments[1])};
        if(!proof) { return proof.error == access_error::out_of_bounds; }
        using shadow = decltype(view);
        auto tag{view.pointer_tag(arguments[0])};
        if(operation == opcode::randomstore || operation == opcode::randomstorez)
        { tag = static_cast<::std::uint8_t>(random & shadow::maximum_tag); }
        else if(operation == opcode::hintstore || operation == opcode::hintstorez)
        { tag = static_cast<::std::uint8_t>((view.pointer_tag(arguments[2]) + arguments[3]) & shadow::maximum_tag); }
        else if(operation == opcode::untagstore || operation == opcode::untagstorez) { tag = 0; }

        auto const first{proof.address / granule_size};
        auto const last{(proof.address + arguments[1] - 1) / granule_size};
        bool allowed{true};
        allocation_details::visit_directory(directory, first, last, [&](managed_allocations::extent const& item) noexcept
        {
            if((item.first <= last && first <= item.last) || item.tag == tag ||
                (hardware && (item.tag & 15u) == (tag & 15u))) { allowed = false; }
        });
        return allowed;
    }

    namespace allocation_details
    {
        [[nodiscard,gnu::always_inline]] inline bool matches_issued(managed_allocations::location const& found, ::std::uint8_t tag) noexcept
        { return static_cast<bool>(found) && !found.permanent() && found.tag() == tag; }

        [[nodiscard,gnu::always_inline]] inline bool forbid_extent(allocation_neighborhood& colors, managed_allocations::extent const& item,
                                                ::std::uint64_t first, ::std::uint64_t last) noexcept
        {
            colors.forbid(item.tag);
            return item.first <= last && first <= item.last;
        }

        // A short software transition either commits in full or leaves both the
        // owner and the entropy stream untouched for the general transition.
        // try_entropy consumes its buffered word only when selection succeeds.
        template<opcode Operation, ::std::unsigned_integral Address, typename TryEntropy, bool UseBmi2 = false>
        [[nodiscard,gnu::always_inline]] inline bool transition_in_short_window(managed_allocations& directory,
            Address input, Address length, ::std::span<::std::byte> data, shadow_view<Address,false> const& view,
            ::std::uint64_t address, typename shadow_view<Address,false>::short_allocation_tags tags,
            ::std::span<::std::uint8_t const> neighbors, TryEntropy& try_entropy, Address& value) noexcept
        {
            static_assert(is_allocation_operation(Operation));
            auto const first{address / granule_size}, last{first + length / granule_size - 1u};
            if constexpr(Operation == opcode::activate || Operation == opcode::release)
            {
                auto const found{directory.locate_indexed(first,last)};
                if(!matches_issued(found,view.pointer_tag(input))) { return false; }
                if constexpr(Operation == opcode::activate)
                {
                    if(found.active() || !tags.matches(found.parent())) { return false; }
                    tags.store(found.tag());
                    static_cast<void>(view.template write_hw_tags<false>(first, length / granule_size, found.tag()));
                    directory.activate(found);
                    value=input;
                }
                else
                {
                    auto const active{found.active()};
                    auto const parent{found.parent()};
                    if(!tags.matches(active ? found.tag() : parent)) { return false; }
                    value=view.with_tag(input,parent);
                    if(active)
                    {
                        tags.store(parent);
                        static_cast<void>(view.template write_hw_tags<false>(first, length / granule_size, parent));
                    }
                    directory.remove(found);
                }
            }
            else
            {
                if(view.pointer_tag(input) || !tags.matches(0u)) { return false; }
                allocation_neighborhood colors{sizeof(Address) == 4u ? address_width::i32 : address_width::i64};
                auto page{directory.visit_indexed_colors<reach>(first,last,
                    [&] [[gnu::always_inline]] (auto left,auto right) noexcept { colors.forbid_tags(left,right); },
                    [&] [[gnu::always_inline]] (::std::uint8_t tag) noexcept { colors.forbid(tag); })};
                if(!page)
                {
                    bool overlaps{};
                    page=directory.visit_indexed_window<reach>(first,last,[&] [[gnu::always_inline]] (managed_allocations::extent const& item) noexcept
                    { overlaps |= forbid_extent(colors,item,first,last); });
                    if(!page || overlaps)
                    {
                        directory.discard_empty_page(page);
                        return false;
                    }
                }
                colors.forbid_tags(neighbors.template first<reach>(),neighbors.template last<reach>());
                ::std::uint8_t tag{};
                if(!try_entropy([&] [[gnu::always_inline]] (::std::uint16_t word) noexcept { return colors.template select_fast<UseBmi2>(word,tag); }))
                {
                    directory.discard_empty_page(page);
                    return false;
                }
                // The proven page already owns this slot. Nothing below can
                // allocate, fail, call outside the snapshot or request entropy.
                directory.add_to_page(page,{first,last,tag,0u,Operation != opcode::reserve,false});
                if constexpr(Operation != opcode::reserve)
                {
                    tags.store(tag);
                    bool const hw_zeroed{view.template write_hw_tags<Operation == opcode::claimz>(first, length / granule_size, tag)};
                    if constexpr(Operation == opcode::claimz)
                    {
                        if(!hw_zeroed)
                        { operation_details::zero_memory<false>(data.data()+static_cast<::std::size_t>(address),static_cast<::std::size_t>(length)); }
                    }
                }
                value=view.with_tag(input,tag);
            }
            return true;
        }

        // Resolve the entire private data/shadow window before changing any state.
        template<opcode Operation, ::std::unsigned_integral Address, typename TryEntropy>
        [[nodiscard,gnu::always_inline]] inline bool try_short_private_transition(managed_allocations& directory,
            Address input, Address length, ::std::span<::std::byte> data, shadow_view<Address,false> const& view,
            TryEntropy&& try_entropy, Address& value) noexcept
        {
            auto const tags{view.short_software_allocation(input,length)};
            auto const address{static_cast<::std::uint64_t>(view.canonical_address(input))};
            if(!tags || address+length > data.size()) { return false; }
            ::std::span<::std::uint8_t const> neighbors{};
            if constexpr(Operation != opcode::activate && Operation != opcode::release)
            {
                auto const first{address / granule_size}, last{first + length / granule_size - 1u};
                if(first < reach || last+reach > (data.size()-1u)/granule_size) { return false; }
                neighbors=view.private_tag_window(first-reach,last+reach);
                if(neighbors.empty()) { return false; }
            }
            return transition_in_short_window<Operation>(directory,input,length,data,view,address,tags,neighbors,try_entropy,value);
        }

        // Shared short software transition under the caller's snapshot and exclusive tag lease.
        template<opcode Operation, ::std::unsigned_integral Address, typename TryEntropy, bool UseBmi2 = false>
        [[nodiscard,gnu::always_inline]] inline bool try_short_shared_transition(managed_allocations& directory,
            Address input, Address length, ::std::span<::std::byte> data, shadow_view<Address,true> const& view,
            ::std::atomic<::std::uint8_t>* raw_tags, TryEntropy& try_entropy, Address& value) noexcept
        {
            static_assert(is_allocation_operation(Operation));
            if(!raw_tags || !length || length > granule_size * managed_allocations::indexed_granule_limit || ((input | length) & (granule_size - 1u))) { return false; }
            auto const proof{view.bounds(input, 0u, length)};
            if(!proof || proof.address + length > data.size()) { return false; }
            auto const address{proof.address};
            auto const first{address / granule_size}, last{first + length / granule_size - 1u};
            auto const count{static_cast<::std::size_t>(length / granule_size)};
            auto* const center{raw_tags + static_cast<::std::size_t>(first)};
            if(count == 1u) [[likely]]
            {
                if constexpr(Operation == opcode::release)
                {
                    ::std::uint8_t parent{};
                    if(!directory.try_release_one_granule_atomic(first, view.pointer_tag(input), center, parent))
                    { return false; }
                    value = view.with_tag(input, parent);
                    return true;
                }
                else if constexpr(Operation == opcode::activate)
                {
                    if(!directory.try_activate_one_granule_atomic(first, view.pointer_tag(input), center))
                    { return false; }
                    value = input;
                    return true;
                }
            }
            auto const matches_slice{[&] [[gnu::always_inline]] (::std::uint8_t expected) noexcept
            {
                if(count == 1u) [[likely]]
                { return center[0].load(::std::memory_order_relaxed) == expected; }
                ::std::size_t i{};
                if constexpr(::std::atomic_ref<::std::uint64_t>::is_always_lock_free)
                {
                    constexpr auto align{::std::atomic_ref<::std::uint64_t>::required_alignment};
                    if(count >= align)
                    {
                        auto const base_addr{reinterpret_cast<::std::uintptr_t>(center)};
                        while(i < count && ((base_addr + i) & (align - 1uz)) != 0uz)
                        {
                            if(center[i].load(::std::memory_order_relaxed) != expected) { return false; }
                            ++i;
                        }
                        auto const rep{static_cast<::std::uint64_t>(expected) * UINT64_C(0x0101010101010101)};
                        while(i + 8uz <= count)
                        {
                            auto const w{::std::atomic_ref<::std::uint64_t>(
                                *reinterpret_cast<::std::uint64_t*>(center + i)).load(::std::memory_order_relaxed)};
                            if(w != rep) { return false; }
                            i += 8uz;
                        }
                    }
                }
                for(; i != count; ++i)
                { if(center[i].load(::std::memory_order_relaxed) != expected) { return false; } }
                return true;
            }};
            auto const store_slice{[&] [[gnu::always_inline]] (::std::uint8_t tag) noexcept
            {
                if(count == 1u) [[likely]]
                { center[0].store(tag, ::std::memory_order_relaxed); return; }
                ::std::size_t i{};
                if constexpr(::std::atomic_ref<::std::uint64_t>::is_always_lock_free)
                {
                    constexpr auto align{::std::atomic_ref<::std::uint64_t>::required_alignment};
                    if(count >= align)
                    {
                        auto const base_addr{reinterpret_cast<::std::uintptr_t>(center)};
                        while(i < count && ((base_addr + i) & (align - 1uz)) != 0uz)
                        { center[i++].store(tag, ::std::memory_order_relaxed); }
                        auto const rep{static_cast<::std::uint64_t>(tag) * UINT64_C(0x0101010101010101)};
                        while(i + 8uz <= count)
                        {
                            ::std::atomic_ref<::std::uint64_t>(
                                *reinterpret_cast<::std::uint64_t*>(center + i)).store(rep, ::std::memory_order_relaxed);
                            i += 8uz;
                        }
                    }
                }
                for(; i != count; ++i)
                { center[i].store(tag, ::std::memory_order_relaxed); }
            }};
            if constexpr(Operation == opcode::activate || Operation == opcode::release)
            {
                auto const found{directory.locate_indexed(first,last)};
                if(!matches_issued(found,view.pointer_tag(input))) { return false; }
                if constexpr(Operation == opcode::activate)
                {
                    if(found.active() || !matches_slice(found.parent())) { return false; }
                    store_slice(found.tag());
                    directory.activate(found);
                    value=input;
                }
                else
                {
                    auto const active{found.active()};
                    auto const parent{found.parent()};
                    if(!matches_slice(active ? found.tag() : parent)) { return false; }
                    value=view.with_tag(input,parent);
                    if(active) { store_slice(parent); }
                    directory.remove(found);
                }
            }
            else
            {
                if(first < reach || !data.size() || last + reach > (data.size() - 1u) / granule_size) { return false; }
                if(view.pointer_tag(input) || !matches_slice(0u)) { return false; }
                allocation_neighborhood colors{sizeof(Address) == 4u ? address_width::i32 : address_width::i64};
                auto page{count == 1u ?
                    directory.template visit_indexed_colors_one<reach>(first,
                        [&] [[gnu::always_inline]] (auto left,auto right) noexcept { colors.forbid_tags(left,right); },
                        [&] [[gnu::always_inline]] (::std::uint8_t tag) noexcept { colors.forbid(tag); }) :
                    directory.template visit_indexed_colors<reach>(first,last,
                        [&] [[gnu::always_inline]] (auto left,auto right) noexcept { colors.forbid_tags(left,right); },
                        [&] [[gnu::always_inline]] (::std::uint8_t tag) noexcept { colors.forbid(tag); })};
                if(!page) [[unlikely]]
                {
                    bool overlaps{};
                    page=directory.visit_indexed_window<reach>(first,last,[&] [[gnu::always_inline]] (managed_allocations::extent const& item) noexcept
                    { overlaps |= forbid_extent(colors,item,first,last); });
                    if(!page || overlaps)
                    {
                        directory.discard_empty_page(page);
                        return false;
                    }
                }
                ::std::uint8_t left_tags[reach], right_tags[reach];
                for(::std::size_t i{}; i != reach; ++i)
                {
                    left_tags[i] = raw_tags[static_cast<::std::size_t>(first - reach) + i].load(::std::memory_order_relaxed);
                    right_tags[i] = raw_tags[static_cast<::std::size_t>(last + 1u) + i].load(::std::memory_order_relaxed);
                }
                colors.forbid_tags(::std::span<::std::uint8_t const, reach>{left_tags},
                                   ::std::span<::std::uint8_t const, reach>{right_tags});
                ::std::uint8_t tag{};
                if(!try_entropy([&] [[gnu::always_inline]] (::std::uint16_t word) noexcept { return colors.template select_fast<UseBmi2>(word,tag); }))
                {
                    directory.discard_empty_page(page);
                    return false;
                }
                if(count == 1u) [[likely]]
                {
                    directory.template add_one_to_page_t<Operation != opcode::reserve>(page, first, tag);
                    if constexpr(Operation != opcode::reserve) { center[0].store(tag, ::std::memory_order_relaxed); }
                }
                else
                {
                    directory.add_to_page(page,{first,last,tag,0u,Operation != opcode::reserve,false});
                    if constexpr(Operation != opcode::reserve) { store_slice(tag); }
                }
                if constexpr(Operation == opcode::claimz)
                { operation_details::zero_memory<true>(data.data()+static_cast<::std::size_t>(address),static_cast<::std::size_t>(length)); }
                value=view.with_tag(input,tag);
            }
            return true;
        }

        // An instruction selected during native lowering can pass an integral_constant
        // here. The ordinary interpreter passes its decoded opcode to the same kernel.
        // A false entropy callback requests a refill outside the current owner snapshot.
        template<typename Operation, ::std::unsigned_integral Address, bool Shared, typename Entropy>
        [[nodiscard,gnu::always_inline]] inline operation_result<Address> transition(managed_allocations& directory,
            bool hardware, Operation operation, Address input, Address length, ::std::span<::std::byte> data,
            shadow_view<Address,Shared> const& view, Entropy&& get_entropy, bool& retry) noexcept
        {
            operation_result<Address> result{.value = input};
            auto const fail{[&](operation_error error) noexcept { result.error = error; return result; }};
            auto const range{view.allocation(input,length)};
            result.access = range.bounds();
            if(!result.access) { return fail(operation_error::memory_access); }
            auto const address{result.access.address};
            if(!length || (address % granule_size) || (length % granule_size))
            { return fail(operation_error::invalid_allocation); }
            ::std::uint16_t entropy{};
            if(operation != opcode::activate && operation != opcode::release && !get_entropy(entropy))
            { return result; }
            auto const first{address / granule_size}, last{(address + length - 1) / granule_size};
            auto const input_tag{view.pointer_tag(input)};
            auto commit{[&] [[gnu::always_inline]] (::std::uint8_t tag, bool zero_data, bool& hw_zeroed) noexcept
            {
                hw_zeroed = false;
                Address const tagged{view.with_tag(input,tag)};
                operation_result<Address> stored{.value=tagged};
                // A successful shadow proof puts the exclusive end within the
                // address capacity. The data span can still be shorter.
                if(address + length > data.size())
                { stored.access={.error=access_error::out_of_bounds,.address=address}; }
                else if constexpr(Shared) { stored.access=view.store(tagged,length); }
                else { stored.access=range.store(tag,zero_data,&hw_zeroed); }
                if(!stored.access) { stored.error=operation_error::memory_access; }
                return stored;
            }};
            if(operation == opcode::activate || operation == opcode::release)
            {
                auto const found{directory.locate(first,last)};
                if(!matches_issued(found,input_tag) || (operation == opcode::activate && found.active()))
                { return fail(operation_error::invalid_allocation); }
                result.access = range.check(found.active() ? found.tag() : found.parent());
                if(!result.access) { return fail(operation_error::memory_access); }
                bool dummy_hw_zeroed{};
                if(operation == opcode::activate)
                {
                    result = commit(found.tag(), false, dummy_hw_zeroed);
                    if(result) { directory.activate(found); }
                    return result;
                }
                result.value = view.with_tag(input, found.parent());
                if(found.active()) { result = commit(found.parent(), false, dummy_hw_zeroed); }
                if(result) { directory.remove(found); }
                return result;
            }
            if(input_tag) { return fail(operation_error::invalid_allocation); }
            result.access = range.check(input_tag);
            if(!result.access) { return fail(operation_error::memory_access); }
            allocation_neighborhood colors{sizeof(Address) == 4 ? address_width::i32 : address_width::i64, hardware};
            bool overlaps{};
            auto const page{allocation_details::visit_directory(directory, first, last, [&](managed_allocations::extent const& item) noexcept
            {
                overlaps |= forbid_extent(colors,item,first,last);
            })};
            if(overlaps) { return fail(operation_error::allocation_conflict); }
            auto const count{data.size() / granule_size + (data.size() % granule_size != 0)};
            if(!allocation_details::forbid_backing_neighbors(colors,view,first,last,count,result.access))
            { return fail(operation_error::memory_access); }
            ::std::uint8_t tag{};
            auto const selection{colors.select(entropy, tag)};
            if(selection == tag_selection::retry_entropy) { retry = true; return result; }
            if(selection == tag_selection::no_color) { return fail(operation_error::allocation_no_color); }
            bool const activate{operation != opcode::reserve};
            managed_allocations::extent const item{first,last,tag,input_tag,activate,false};
            bool const added{directory.add_private(item,page)};
            if(!added)
            { return fail(operation_error::allocation_resource_limit); }
            result.value = view.with_tag(input, tag);
            if(activate)
            {
                bool hw_zeroed{};
                result=commit(tag, operation == opcode::claimz, hw_zeroed);
                if(result && operation == opcode::claimz && !hw_zeroed)
                {
                    operation_details::zero_memory<Shared>(view.native_pointer(data.data(),result.access),static_cast<::std::size_t>(length));
                }
                if(!result) { directory.remove(directory.locate(first,last)); }
            }
            return result;
        }
    }

    /// @brief Apply a decoded lifecycle operation with entropy already drawn by the caller.
    template<::std::unsigned_integral Address, bool Shared, typename Operation>
    [[nodiscard]] inline operation_result<Address> transition_allocation(managed_allocations& directory,
        bool hardware, Operation operation, ::std::span<Address const> arguments, ::std::span<::std::byte> data,
        shadow_view<Address,Shared> view, ::std::uint16_t entropy, bool& retry) noexcept
    {
        return allocation_details::transition(directory,hardware,operation,arguments[0],arguments[1],data,view,
            [entropy](::std::uint16_t& word) noexcept { word=entropy; return true; },retry);
    }
}
