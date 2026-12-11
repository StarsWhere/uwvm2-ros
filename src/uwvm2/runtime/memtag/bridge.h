/*************************************************************
 * UlteSoft WebAssembly Virtual Machine (Version 2)          *
 * Copyright (c) 2025-present UlteSoft. All rights reserved. *
 * Licensed under the APL-2.0 License (see LICENSE file).    *
 *************************************************************/
#pragma once
#ifndef UWVM_MODULE
# include <atomic>
# include <concepts>
# include <cstddef>
# include <cstdint>
# include <cstring>
# include <memory>
# include <span>
# include <type_traits>
# include <utility>
# include <uwvm2/utils/macro/push_macros.h>
# include <uwvm2/object/memory/linear/impl.h>
# include <uwvm2/extension/memtag/operations.h>
# include <uwvm2/extension/memtag/allocation_transition.h>
# include <uwvm2/extension/memtag/software_x86.h>
# include "random.h"
# include "native_pointer.h"
# include "deferred.h"
#endif
#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif
UWVM_MODULE_EXPORT namespace uwvm2::runtime::memtag
{
    enum class bridge_error : unsigned { none, invalid_owner, entropy_unavailable };
    template<::std::unsigned_integral Address>
    struct execution_result
    {
        ::uwvm2::extension::memtag::operation_result<Address> operation{};
        bridge_error error{};
        [[nodiscard]] constexpr explicit operator bool() const noexcept
        { return error == bridge_error::none && static_cast<bool>(operation); }
    };

    namespace details
    {
        // Keep logging and host I/O out of the private integer checker's
        // inline budget. This cold path still proves the whole span first.
        template<bool Guest,typename View,typename Address>
        [[nodiscard,gnu::noinline,gnu::cold]] inline auto check_view_logged(
            View const& view,Address pointer,::std::uint64_t offset,
            ::std::uint64_t bytes,::std::uint64_t memory_index) noexcept
        {
            auto result{view.bounds(pointer,offset,bytes)};
            if(!result) { return result; }
            ::std::uint64_t done{};
            while(done!=bytes)
            {
                auto const remaining{16u-((result.address+done)&15u)};
                auto const chunk{bytes-done<remaining ? bytes-done:remaining};
                auto checked{view.check(pointer,offset+done,chunk)};
                checked=deferred::defer_if_requested(checked,pointer,memory_index,Guest);
                if(!checked) { return checked; }
                done+=chunk;
            }
            return result;
        }
        // The private interpreter emitter owns this three-u64 native bytecode
        // prefix. Decode it only on failure, while the complete owner span is
        // still pinned. No Guest address can supply or change this provenance.
        template<bool Guest,typename View,typename Address>
        [[nodiscard,gnu::noinline,gnu::cold]] inline ::uwvm2::extension::memtag::access_error check_view_with_origin(
            View const& view,Address pointer,::std::uint64_t offset,::std::uint64_t bytes,
            ::std::uint64_t memory_index,::uwvm2::extension::memtag::access_result const& initial,
            ::std::byte const* encoded) noexcept
        {
            namespace mt=::uwvm2::extension::memtag;
            if(!encoded) { return mt::access_error::memory_not_representable; }
            auto result{initial};
            ::std::uint64_t location[3]{};
            ::std::memcpy(location,encoded,sizeof(location));
            if(!mt::logging_requested())
            {
                if constexpr(Guest)
                {
                    deferred::record_llvm_at(memory_index,pointer,result.mismatch_granule,
                        result.pointer_tag,result.allocation_tag,location[0],location[1],location[2]);
                    result.error=mt::access_error::none;
                }
                return result.error;
            }
            result=view.bounds(pointer,offset,bytes);
            if(!result) { return result.error; }
            ::std::uint64_t done{};
            while(done!=bytes)
            {
                auto const remaining{16u-((result.address+done)&15u)};
                auto const chunk{bytes-done<remaining ? bytes-done:remaining};
                auto checked{view.check(pointer,offset+done,chunk)};
                if(checked.error==mt::access_error::tag_mismatch)
                {
                    deferred::record_llvm_at(memory_index,pointer,checked.mismatch_granule,
                        checked.pointer_tag,checked.allocation_tag,location[0],location[1],location[2]);
                }
                else if(!checked) { return checked.error; }
                done+=chunk;
            }
            return result.error;
        }
        template<bool Guest,typename View,typename Address>
        [[nodiscard,gnu::always_inline]] inline auto check_view(View const& view,Address pointer,
            ::std::uint64_t offset,::std::uint64_t bytes,::std::uint64_t memory_index,
            ::std::uint8_t comparison_mask=0xffu) noexcept
        {
            namespace mt=::uwvm2::extension::memtag;
            auto result{view.check(pointer,offset,bytes,comparison_mask)};
            // The complete normal proof is also the no-violation log fast path.
            // Only a mismatch needs the cold per-granule reporting walk; bounds
            // failures still return unchanged before any pointer is formed.
            if(result.error==mt::access_error::tag_mismatch && mt::logging_requested()) [[unlikely]]
            { return check_view_logged<Guest>(view,pointer,offset,bytes,memory_index); }
            if constexpr(Guest)
            { result=deferred::defer_if_requested(result,pointer,memory_index); }
            return result;
        }
        // The enclosing execution lease owns Memory. Imports resolve to this
        // same native owner before entry; a module index is never an identity.
        // A callback may neither retain a span/pointer nor invoke guest code or
        // trap. The mapping and its published length cover the entire callback.
        template<typename Memory, typename Function>
        [[gnu::always_inline]] inline auto with_snapshot(Memory const& memory, Function&& function) noexcept
        {
            static_assert(noexcept(function(::std::span<::std::byte>{})));
            auto span{[](::std::byte* begin, ::std::size_t bytes) noexcept
            { return ::std::span<::std::byte>{begin,begin == nullptr ? 0u : bytes}; }};
            static_assert(Memory::can_mmap);
            auto const data{memory.memory_length_p == nullptr ? ::std::span<::std::byte>{} :
                span(memory.memory_begin,memory.memory_length_p->load(::std::memory_order_acquire))};
            return function(data);
        }
        template<::std::unsigned_integral Address, bool Shared, typename Memory>
        [[nodiscard]] inline bool configured(Memory const& memory) noexcept
        {
            constexpr auto width{sizeof(Address)==4u ?
                ::uwvm2::extension::memtag::address_width::i32 : ::uwvm2::extension::memtag::address_width::i64};
            return memory.memtag_shadow.ignored_bits() && memory.memtag_shadow.width()==width &&
                   memory.memtag_shadow.shared()==Shared &&
                   (!Shared || memory.memtag_shadow.shared_tag_lease_ready());
        }
    }

    namespace details
    {
        // Equivalent to with_snapshot + a private tag lease, flattened for the
        // interpreter register-ring handler. mmap pins its stable reservation;
        // the live acquired length and complete bounds/tag proof still precede
        // pointer formation. A private tag lease does not acquire a lock.
        template<::std::unsigned_integral Address,bool Guest,bool StoreOp=true,typename Memory,typename Function>
        [[nodiscard,gnu::always_inline]] inline auto with_private_origin_access(
            Memory const& memory,Address pointer,::std::uint64_t offset,::std::uint64_t bytes,
            Function&& function,::std::byte const* encoded_origin) noexcept
        {
            namespace mt=::uwvm2::extension::memtag;
            static_assert(Memory::can_mmap);
            static_assert(::std::is_nothrow_invocable_r_v<void,Function,::std::span<::std::byte>>);
            if constexpr(Guest) { if(!deferred::poll())return mt::access_result{.error=mt::access_error::memory_not_representable}; }
            if(!configured<Address,false>(memory))
            { return mt::access_result{.error=mt::access_error::memory_not_representable}; }
            auto const length{memory.memory_length_p?memory.memory_length_p->load(::std::memory_order_acquire):0u};
            auto const view{memory.memtag_shadow.template view<Address,false>(length)};
            ::std::uint8_t comparison_mask{0xffu};
            if constexpr(!StoreOp)
            {
                if(!memory.memtag_shadow.hardware_active() &&
                   mt::store_only_requested() && !mt::logging_requested())
                { comparison_mask=0u; }
            }
            auto result{view.check(pointer,offset,bytes,comparison_mask)};
            if(result.error==mt::access_error::tag_mismatch) [[unlikely]]
            {
                // Returning only the error keeps the original proved address
                // in SSA; the cold reporter never chooses an access address.
                result.error=check_view_with_origin<Guest>(view,pointer,offset,bytes,
                    memory.diagnostic_owner_memory_index,result,encoded_origin);
            }
            if(result)
            { ::std::forward<Function>(function)(::std::span<::std::byte>{native_pointer_unlocked(memory,result),static_cast<::std::size_t>(bytes)}); }
            return result;
        }
    }
    // Full-width offsets/lengths are preserved even on 32-bit hosts. The callback
    // receives only the proven byte range, and only while the memory is pinned.
    // It must perform host work synchronously and must not retain the span.
    template<::std::unsigned_integral Address, bool Shared, bool Guest, bool Enforcing = false, bool ExplicitOrigin = false, bool StoreOp = true, typename Memory, typename Function>
    [[nodiscard]] inline ::uwvm2::extension::memtag::access_result with_access_policy(
        Memory const& memory, Address pointer, ::std::uint64_t offset, ::std::uint64_t bytes,
        Function&& function,::std::byte const* encoded_origin=nullptr) noexcept
    {
        namespace mt = ::uwvm2::extension::memtag;
        static_assert(!ExplicitOrigin || (!Shared && !Enforcing));
        static_assert(::std::is_nothrow_invocable_r_v<void,Function,::std::span<::std::byte>>);
        if constexpr(ExplicitOrigin && Memory::can_mmap)
        {
            return details::with_private_origin_access<Address,Guest,StoreOp>(memory,pointer,offset,bytes,
                ::std::forward<Function>(function),encoded_origin);
        }
        if constexpr(Guest) { if(!deferred::poll())return mt::access_result{.error=mt::access_error::memory_not_representable}; }
        if(!details::configured<Address,Shared>(memory))
        { return {.error=mt::access_error::memory_not_representable}; }
        return details::with_snapshot(memory,[&](::std::span<::std::byte> data) noexcept
        {
            return memory.memtag_shadow.template with_shared_tag_lease<Shared>([&]() noexcept
            {
                auto const view{memory.memtag_shadow.template view<Address,Shared>(data.size())};
                ::std::uint8_t comparison_mask{0xffu};
                if constexpr(Guest)
                {
                    if(memory.memtag_shadow.hardware_active() &&
                       mt::hardware_checked_access_requested() &&
                       (mt::asynchronous_requested() || !deferred::controlled_fault_delivery()))
                    { comparison_mask=0u; }
                }
                if constexpr(!Enforcing && !StoreOp)
                {
                    if(!memory.memtag_shadow.hardware_active() &&
                       mt::store_only_requested() && !mt::logging_requested())
                    { comparison_mask=0u; }
                }
                // Ordinary hardware execution delegates the low nibble to the
                // physical access. A native recording owner additionally proves
                // sync accesses before entering the callback: a SIGSEGV must not
                // skip C++ tag/relocation leases or prevent sealing its history.
                // Hardware remains enabled, and ASYNC uses the actual signal
                // latch. All owner layouts expose exactly four tag bits.
                mt::access_result result{};
                if constexpr(Enforcing)
                {
                    static_assert(!Guest);
                    // The trusted translator chooses this only for immutable
                    // sync/crash launch policy. Keep the exact complete proof;
                    // no report/delivery flag is read on each scalar access.
                    result=view.check(pointer,offset,bytes,comparison_mask);
                }
                else if constexpr(ExplicitOrigin)
                {
                    result=view.check(pointer,offset,bytes,comparison_mask);
                    if(result.error==mt::access_error::tag_mismatch) [[unlikely]]
                    { result.error=details::check_view_with_origin<Guest>(view,pointer,offset,bytes,
                        memory.diagnostic_owner_memory_index,result,encoded_origin); }
                }
                else { result=details::check_view<Guest>(view,pointer,offset,bytes,
                    memory.diagnostic_owner_memory_index,comparison_mask); }
                if(result)
                {
                    // [owner bytes ... proven range ...] end
                    // [safe                            ]
                    // Pointer formation follows the complete bounds/tag proof.
                    ::std::forward<Function>(function)(::std::span<::std::byte>{
                        native_pointer_unlocked(memory,result),static_cast<::std::size_t>(bytes)});
                }
                return result;
            });
        });
    }
    template<::std::unsigned_integral Address, bool Shared, typename Memory, typename Function>
    [[nodiscard]] inline auto with_checked_access(Memory const& memory,Address pointer,
        ::std::uint64_t offset,::std::uint64_t bytes,Function&& function) noexcept
    { return with_access_policy<Address,Shared,false>(memory,pointer,offset,bytes,::std::forward<Function>(function)); }
    template<bool StoreOp, ::std::unsigned_integral Address, bool Shared, typename Memory, typename Function>
    [[nodiscard]] inline auto with_guest_op_access(Memory const& memory,Address pointer,
        ::std::uint64_t offset,::std::uint64_t bytes,Function&& function) noexcept
    {
        namespace mt = ::uwvm2::extension::memtag;
        bool const async_for_op{mt::asymmetric_requested() ? StoreOp : mt::asynchronous_requested()};
        if(!async_for_op && !mt::logging_requested() && !mt::hardware_checked_access_requested()) [[likely]]
        { return with_access_policy<Address,Shared,false,false,false,StoreOp>(memory,pointer,offset,bytes,::std::forward<Function>(function)); }
        return with_access_policy<Address,Shared,true,false,false,StoreOp>(memory,pointer,offset,bytes,::std::forward<Function>(function));
    }
    template<::std::unsigned_integral Address, bool Shared, typename Memory, typename Function>
    [[nodiscard]] inline auto with_guest_access(Memory const& memory,Address pointer,
        ::std::uint64_t offset,::std::uint64_t bytes,Function&& function) noexcept
    {
        return with_guest_op_access<true,Address,Shared>(memory,pointer,offset,bytes,::std::forward<Function>(function));
    }
    template<::std::unsigned_integral Address, bool Shared, typename Memory>
    [[nodiscard]] inline ::uwvm2::extension::memtag::access_result check_access(
        Memory const& memory, Address pointer, ::std::uint64_t offset, ::std::uint64_t bytes) noexcept
    {
        return with_checked_access<Address,Shared>(memory,pointer,offset,bytes,
            [](::std::span<::std::byte>) noexcept {});
    }


    struct copy_access_result
    {
        ::uwvm2::extension::memtag::access_result access{};
        bool source_failed{};
        [[nodiscard]] constexpr explicit operator bool() const noexcept { return static_cast<bool>(access); }
    };
    namespace details
    {
        template<typename Memory,typename Function>
        inline auto with_two_snapshots(Memory const& destination,Memory const& source,Function&& function) noexcept
        {
            // Aliases pin once. Distinct relocating owners always acquire pins
            // in the same total native-object order, including reverse copies.
            if(::std::addressof(destination)==::std::addressof(source))
            { return with_snapshot(destination,[&](::std::span<::std::byte> data) noexcept { return function(data,data); }); }
            if(reinterpret_cast<::std::uintptr_t>(::std::addressof(source))<
               reinterpret_cast<::std::uintptr_t>(::std::addressof(destination)))
            {
                return with_snapshot(source,[&](::std::span<::std::byte> source_data) noexcept
                { return with_snapshot(destination,[&](::std::span<::std::byte> destination_data) noexcept
                  { return function(destination_data,source_data); }); });
            }
            return with_snapshot(destination,[&](::std::span<::std::byte> destination_data) noexcept
            { return with_snapshot(source,[&](::std::span<::std::byte> source_data) noexcept
              { return function(destination_data,source_data); }); });
        }
        template<typename Memory,typename Function>
        inline auto with_two_tag_leases(Memory const& destination,Memory const& source,Function&& function) noexcept
        {
            auto one{[&](Memory const& memory,auto&& continuation) noexcept
            { return memory.memtag_shadow.template with_shared_tag_lease<true>(::std::forward<decltype(continuation)>(continuation)); }};
            if(::std::addressof(destination)==::std::addressof(source))
            { return one(destination,::std::forward<Function>(function)); }
            // with_two_snapshots already holds ALL relocation pins. Never
            // acquire a second pin after taking the first owner's tag lease.
            if(reinterpret_cast<::std::uintptr_t>(::std::addressof(source))<
               reinterpret_cast<::std::uintptr_t>(::std::addressof(destination)))
            { return one(source,[&]() noexcept { return one(destination,::std::forward<Function>(function)); }); }
            return one(destination,[&]() noexcept { return one(source,::std::forward<Function>(function)); });
        }
        template<bool Guest,::std::unsigned_integral Address,typename Memory>
        [[nodiscard]] inline ::uwvm2::extension::memtag::access_result check_snapshot(
            Memory const& memory,::std::span<::std::byte> data,Address pointer,::std::uint64_t bytes,
            ::std::uint8_t comparison_mask=0xffu) noexcept
        {
            namespace mt=::uwvm2::extension::memtag;
            // This mixed-memory helper is only used by a caller that admits
            // both ordinary and tagged owners. Ordinary addresses keep every
            // original bit and have no tag-domain capacity restriction.
            if(!memory.memtag_shadow.enabled())
            {
                auto const address{memory.memtag_shadow.canonical_address(pointer)};
                if(bytes>data.size() || address>data.size()-bytes)
                { return {.error=mt::access_error::out_of_bounds,.address=address}; }
                return {.address=address};
            }
            if(memory.memtag_shadow.shared())
            {
                if(!configured<Address,true>(memory)) { return {.error=mt::access_error::memory_not_representable}; }
                return check_view<Guest>(memory.memtag_shadow.template view<Address,true>(data.size()),pointer,0u,bytes,memory.diagnostic_owner_memory_index,comparison_mask);
            }
            if(!configured<Address,false>(memory)) { return {.error=mt::access_error::memory_not_representable}; }
            return check_view<Guest>(memory.memtag_shadow.template view<Address,false>(data.size()),pointer,0u,bytes,memory.diagnostic_owner_memory_index,comparison_mask);
        }
    }
    template<bool Guest,::std::unsigned_integral Destination,::std::unsigned_integral Source,typename Memory,typename Function>
    [[nodiscard]] inline copy_access_result with_copy_policy(
        Memory const& destination_memory,Memory const& source_memory,Destination destination,Source source,
        ::std::uint64_t bytes,Function&& function) noexcept
    {
        namespace mt=::uwvm2::extension::memtag;
        static_assert(::std::is_nothrow_invocable_r_v<void,Function,::std::span<::std::byte>,::std::span<::std::byte>>);
        if constexpr(Guest) { if(!deferred::poll())return copy_access_result{{.error=mt::access_error::memory_not_representable},false}; }
        return details::with_two_snapshots(destination_memory,source_memory,
            [&](::std::span<::std::byte> destination_data,::std::span<::std::byte> source_data) noexcept
            {
                return details::with_two_tag_leases(destination_memory,source_memory,[&]() noexcept
                {
                    auto destination_result{details::check_snapshot<Guest>(destination_memory,destination_data,destination,bytes)};
                    if(!destination_result) { return copy_access_result{destination_result,false}; }
                    ::std::uint8_t src_mask{0xffu};
                    if(!source_memory.memtag_shadow.hardware_active() &&
                       mt::store_only_requested() && !mt::logging_requested())
                    { src_mask=0u; }
                    auto source_result{mt::asymmetric_requested() && !mt::logging_requested()
                        ? details::check_snapshot<false>(source_memory,source_data,source,bytes,src_mask)
                        : details::check_snapshot<Guest>(source_memory,source_data,source,bytes,src_mask)};
                    if(!source_result) { return copy_access_result{source_result,true}; }
                    // Both complete ranges, including every intermediate granule,
                    // are proven before the first mutation. No pointer escapes.
                    function(::std::span<::std::byte>{native_pointer_unlocked(destination_memory,destination_result),static_cast<::std::size_t>(bytes)},
                             ::std::span<::std::byte>{native_pointer_unlocked(source_memory,source_result),static_cast<::std::size_t>(bytes)});
                    return copy_access_result{};
                });
            });
    }
    template<::std::unsigned_integral Destination,::std::unsigned_integral Source,typename Memory,typename Function>
    [[nodiscard]] inline copy_access_result with_checked_copy(Memory const& destination_memory,
        Memory const& source_memory,Destination destination,Source source,::std::uint64_t bytes,Function&& function) noexcept
    { return with_copy_policy<false>(destination_memory,source_memory,destination,source,bytes,::std::forward<Function>(function)); }
    template<::std::unsigned_integral Destination,::std::unsigned_integral Source,typename Memory,typename Function>
    [[nodiscard]] inline copy_access_result with_guest_copy(Memory const& destination_memory,
        Memory const& source_memory,Destination destination,Source source,::std::uint64_t bytes,Function&& function) noexcept
    {
        if(!::uwvm2::extension::memtag::asynchronous_requested() && !::uwvm2::extension::memtag::logging_requested()) [[likely]]
        { return with_copy_policy<false>(destination_memory,source_memory,destination,source,bytes,::std::forward<Function>(function)); }
        return with_copy_policy<true>(destination_memory,source_memory,destination,source,bytes,::std::forward<Function>(function));
    }

    // The compiler has proved that this owner has no tag storage. Only a zeroing
    // instruction needs a pinned data snapshot. Shared data still uses atomic stores.
    template<::std::unsigned_integral Address, bool Shared, typename Memory>
    [[nodiscard]] inline execution_result<Address> execute_untagged(Memory const& memory,
        ::uwvm2::extension::memtag::instruction_descriptor const& descriptor, ::std::span<Address const> arguments) noexcept
    {
        namespace mt = ::uwvm2::extension::memtag;
        auto apply = [&](::std::span<::std::byte> data) noexcept
        {
            return mt::execute_operation<false,Address,Shared>(descriptor.operation,arguments,data,
                mt::shadow_view<Address,Shared>{nullptr,0u,0u},[]() noexcept { return 0u; },
                static_cast<Address>(memory.memtag_shadow.address_mask()));
        };
        return {.operation = descriptor.zeroes_memory ? details::with_snapshot(memory,apply) : apply({})};
    }

    template<::uwvm2::extension::memtag::opcode Operation, ::std::unsigned_integral Address, typename Memory>
    [[nodiscard,gnu::always_inline]] inline bool try_short_private_allocation(
        Memory const& memory, Address input, Address length, Address& value) noexcept
    {
        namespace mt=::uwvm2::extension::memtag;
        // Large or unaligned operands go to the full transition before borrowing a snapshot.
        using tags=typename mt::shadow_view<Address,false>::short_allocation_tags;
        if(!tags::supports(input,length)) { return false; }
        auto const make_view{memory.memtag_shadow.template private_view_factory<Address>()};
        if(!make_view || memory.memtag_shadow.hardware_selected()) { return false; }
        return details::with_snapshot(memory,[&] [[gnu::always_inline]] (::std::span<::std::byte> data) noexcept
        {
            auto buffered_entropy{[] [[gnu::always_inline]] (auto&& accept) noexcept { return try_buffered_allocation_entropy_if(accept); }};
            return mt::allocation_details::try_short_private_transition<Operation>(memory.memtag_shadow.allocation_directory(),
                input,length,data,(*make_view)(data.size()),buffered_entropy,value);
        });
    }

    // The ordinary AOT emitter admits only a local, stable software memory64
    // with 16 ignored bits and its tag in the high nibble. The declared minimum
    // stays committed across growth and restore. A window beyond it borrows the
    // current data length and prepared shadow from this same owner. Each shadow
    // byte in the prefix covers a full granule, including both ends of the window.
    template<::uwvm2::extension::memtag::opcode Operation, typename Memory, bool UseBmi2 = false, unsigned TagStart = 60u>
    [[nodiscard,gnu::always_inline]] inline bool try_short_adm16_private_allocation(
        Memory const& memory, ::std::uint64_t input, ::std::uint64_t length,
        ::std::size_t minimum, ::std::uint64_t& value) noexcept
    {
        namespace mt=::uwvm2::extension::memtag;
        using view_type=mt::shadow_view<::std::uint64_t,false>;
        static_assert(Memory::can_mmap);
        constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64,16u,TagStart)};
        using tags_type=view_type::short_allocation_tags;
        if(!tags_type::supports(input,length)) { return false; }
        auto const address{input & geometry.address_mask};
        constexpr bool needs_neighbors{Operation!=mt::opcode::activate && Operation!=mt::opcode::release};
        constexpr ::std::size_t granule_bytes{mt::granule_size}, neighbor_count{mt::allocation_details::reach};
        constexpr auto right{needs_neighbors ? neighbor_count*granule_bytes : 0u};
        // The 48-bit address and bounded length cannot overflow. Prove the
        // whole window once before deriving either the central or adjacent tags.
        auto const end{address+length+right};
        if constexpr(needs_neighbors) { if(address < right) { return false; } }
        auto bytes{minimum};
        if(end>minimum)
        {
            bytes=memory.memory_length_p->load(::std::memory_order_acquire);
            if(end>bytes || bytes>memory.memtag_shadow.prepared_memory_bytes()) { return false; }
        }
        auto* const shadow{static_cast<::std::uint8_t*>(memory.memtag_shadow.tag_data())};
        if(!shadow) { return false; }
        auto* const center{shadow+static_cast<::std::size_t>(address/granule_bytes)};
        auto const count{static_cast<::std::size_t>(length/granule_bytes)};
        auto const tags{tags_type::from_committed_slice({center,count})};
        ::std::span<::std::uint8_t const> neighbors{};
        if constexpr(needs_neighbors)
        { neighbors={center-neighbor_count,count+2u*neighbor_count}; }
        auto const granule_count{(bytes/granule_bytes)+static_cast<::std::size_t>((bytes&(granule_bytes-1u))!=0u)};
        auto const view{view_type{shadow,granule_count,bytes,memory.memtag_shadow.hardware_base(),nullptr,geometry.address_mask,geometry.start_bit}};
        auto buffered_entropy{[] [[gnu::always_inline]] (auto&& accept) noexcept { return try_buffered_allocation_entropy_if(accept); }};
        return mt::allocation_details::transition_in_short_window<Operation, ::std::uint64_t, decltype(buffered_entropy), UseBmi2>(
            memory.memtag_shadow.allocation_directory(),
            input,length,::std::span<::std::byte>{memory.memory_begin,bytes},view,address,tags,neighbors,buffered_entropy,value);
    }

    // Medium/large leaf-compatible private ADM16 fast path (> 64 granules or AVL fallback).
    // Uses exact shadow checks, directory.visit_near, buffered entropy, and spare_nodes_-recycled AVL entries.
    template<::uwvm2::extension::memtag::opcode Operation, typename Memory, unsigned TagStart = 60u>
    [[nodiscard,gnu::always_inline]] inline bool try_medium_adm16_private_allocation(
        Memory const& memory, ::std::uint64_t input, ::std::uint64_t length,
        ::std::size_t minimum, ::std::uint64_t& value) noexcept
    {
        namespace mt = ::uwvm2::extension::memtag;
        using view_type = mt::shadow_view<::std::uint64_t, false>;
        static_assert(Memory::can_mmap);
        static_assert(mt::is_allocation_operation(Operation));
        constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64, 16u, TagStart)};
        constexpr ::std::size_t granule_bytes{mt::granule_size}, neighbor_count{mt::allocation_details::reach};
        if(length == 0u || (input & (granule_bytes - 1u)) != 0u || (length & (granule_bytes - 1u)) != 0u) [[unlikely]]
        { return false; }
        auto const address{input & geometry.address_mask};
        constexpr bool needs_neighbors{Operation != mt::opcode::activate && Operation != mt::opcode::release};
        constexpr ::std::uint64_t right{needs_neighbors ? neighbor_count * granule_bytes : 0u};
        if constexpr(needs_neighbors)
        {
            if((input & geometry.pointer_tag_mask) != 0u || address < right) [[unlikely]] { return false; }
        }
        constexpr auto u64_max{::std::numeric_limits<::std::uint64_t>::max()};
        if(length > u64_max - right || address > u64_max - (length + right)) [[unlikely]] { return false; }
        auto const end{address + length + right};
        auto bytes{minimum};
        if(end > minimum)
        {
            bytes = memory.memory_length_p->load(::std::memory_order_acquire);
            if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) [[unlikely]] { return false; }
        }
        auto* const shadow{static_cast<::std::uint8_t*>(memory.memtag_shadow.tag_data())};
        if(!shadow) [[unlikely]] { return false; }
        auto const count{static_cast<::std::size_t>(length >> 4u)};
        auto const first{address >> 4u};
        auto const last{first + count - 1u};
        auto* const center{shadow + static_cast<::std::size_t>(first)};
        auto& directory{memory.memtag_shadow.allocation_directory()};
        if constexpr(Operation == mt::opcode::activate || Operation == mt::opcode::release)
        {
            auto const input_tag{static_cast<::std::uint8_t>((input >> TagStart) & 15u)};
            auto const found{directory.locate(first, last)};
            if(!found || found.permanent() || found.tag() != input_tag) [[unlikely]] { return false; }
            if constexpr(Operation == mt::opcode::activate)
            {
                if(found.active() || !view_type::matches_committed_private_tags({center, count}, found.parent())) [[unlikely]]
                { return false; }
                ::std::memset(center, found.tag(), count);
                if constexpr(TagStart != 60u)
                {
                    if(auto* const hw_base{memory.memtag_shadow.hardware_base()})
                    { mt::hardware_mte::store_tags_span<false>(hw_base + static_cast<::std::size_t>(address), count, found.tag()); }
                }
                directory.activate(found);
                value = input;
                return true;
            }
            else
            {
                auto const active{found.active()};
                auto const parent{found.parent()};
                if(!view_type::matches_committed_private_tags({center, count}, active ? found.tag() : parent)) [[unlikely]]
                { return false; }
                value = (input & ~geometry.pointer_tag_mask) | (static_cast<::std::uint64_t>(parent) << TagStart);
                if(active)
                {
                    ::std::memset(center, parent, count);
                    if constexpr(TagStart != 60u)
                    {
                        if(auto* const hw_base{memory.memtag_shadow.hardware_base()})
                        { mt::hardware_mte::store_tags_span<false>(hw_base + static_cast<::std::size_t>(address), count, parent); }
                    }
                }
                directory.remove(found);
                return true;
            }
        }
        else
        {
            if(!view_type::matches_committed_private_tags({center, count}, 0u)) [[unlikely]] { return false; }
            mt::allocation_neighborhood colors{mt::address_width::i64};
            bool overlaps{};
            auto const page{mt::allocation_details::visit_directory(directory, first, last,
                [&] [[gnu::always_inline]] (mt::managed_allocations::extent const& item) noexcept
                {
                    colors.forbid(item.tag);
                    overlaps |= (item.first <= last && first <= item.last);
                })};
            if(overlaps) [[unlikely]] { return false; }
            colors.forbid_tags(
                ::std::span<::std::uint8_t const, neighbor_count>{center - neighbor_count, neighbor_count},
                ::std::span<::std::uint8_t const, neighbor_count>{center + count, neighbor_count});
            ::std::uint16_t word{};
            ::std::size_t entropy_pos{};
            if(!try_peek_buffered_allocation_entropy(word, entropy_pos)) [[unlikely]] { return false; }
            ::std::uint8_t tag{};
            if(!colors.template select_fast<false>(word, tag)) [[unlikely]] { return false; }
            if(!directory.add_private(mt::managed_allocations::extent{first, last, tag, 0u, Operation != mt::opcode::reserve, false}, page)) [[unlikely]]
            { return false; }
            commit_buffered_allocation_entropy(entropy_pos);
            if constexpr(Operation != mt::opcode::reserve)
            {
                ::std::memset(center, tag, count);
                if constexpr(TagStart != 60u)
                {
                    if(auto* const hw_base{memory.memtag_shadow.hardware_base()})
                    {
                        mt::hardware_mte::store_tags_span<Operation == mt::opcode::claimz>(
                            hw_base + static_cast<::std::size_t>(address), count, tag);
                        value = input | (static_cast<::std::uint64_t>(tag) << TagStart);
                        return true;
                    }
                }
                if constexpr(Operation == mt::opcode::claimz)
                { mt::operation_details::zero_memory<false>(memory.memory_begin + static_cast<::std::size_t>(address), static_cast<::std::size_t>(length)); }
            }
            value = input | (static_cast<::std::uint64_t>(tag) << TagStart);
            return true;
        }
    }

    // Call-free leaf single-granule (16-byte) fast path for private ADM16 allocations.
    // Handles active/reserved release, activate, and claim/claimz/reserve when
    // the page is open, (tree_reserved | spill_reserved) == 0, and entropy is buffered.
    template<::uwvm2::extension::memtag::opcode Operation, typename Memory, unsigned TagStart = 60u>
    [[nodiscard,gnu::always_inline]] inline bool try_leaf_adm16_private_one_granule(
        Memory const& memory, ::std::uint64_t input, ::std::size_t minimum, ::std::uint64_t& value) noexcept
    {
        namespace mt=::uwvm2::extension::memtag;
        static_assert(Memory::can_mmap);
        constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64,16u,TagStart)};
        constexpr ::std::size_t granule_bytes{mt::granule_size}, neighbor_count{mt::allocation_details::reach};
        if constexpr(Operation == mt::opcode::release)
        {
            if(input & (granule_bytes - 1u)) [[unlikely]] { return false; }
            auto const address{input & geometry.address_mask};
            auto const end{address + granule_bytes};
            if(end > minimum) [[unlikely]]
            {
                auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
                if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) { return false; }
            }
            auto* const shadow{static_cast<::std::uint8_t*>(memory.memtag_shadow.tag_data())};
            if(!shadow) [[unlikely]] { return false; }
            auto const first{address >> 4u};
            auto const input_tag{static_cast<::std::uint8_t>((input >> TagStart) & 15u)};
            if(!memory.memtag_shadow.allocation_directory().try_release_one_granule_leaf(
                   first, input_tag, shadow + static_cast<::std::size_t>(first))) [[unlikely]]
            { return false; }
            if constexpr(TagStart != 60u)
            {
                if(auto* const hw_base{memory.memtag_shadow.hardware_base()})
                { mt::hardware_mte::store_tag(hw_base + static_cast<::std::size_t>(address), 0u); }
            }
            value = input & ~geometry.pointer_tag_mask;
            return true;
        }
        else if constexpr(Operation == mt::opcode::activate)
        {
            if(input & (granule_bytes - 1u)) [[unlikely]] { return false; }
            auto const address{input & geometry.address_mask};
            auto const end{address + granule_bytes};
            if(end > minimum) [[unlikely]]
            {
                auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
                if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) { return false; }
            }
            auto* const shadow{static_cast<::std::uint8_t*>(memory.memtag_shadow.tag_data())};
            if(!shadow) [[unlikely]] { return false; }
            auto const first{address >> 4u};
            auto const input_tag{static_cast<::std::uint8_t>((input >> TagStart) & 15u)};
            if(!memory.memtag_shadow.allocation_directory().try_activate_one_granule(
                   first, input_tag, shadow + static_cast<::std::size_t>(first))) [[unlikely]]
            { return false; }
            if constexpr(TagStart != 60u)
            {
                if(auto* const hw_base{memory.memtag_shadow.hardware_base()})
                { mt::hardware_mte::store_tag(hw_base + static_cast<::std::size_t>(address), input_tag); }
            }
            value = input;
            return true;
        }
        else
        {
            if(input & (geometry.pointer_tag_mask | (granule_bytes - 1u))) [[unlikely]] { return false; }
            auto const address{input & geometry.address_mask};
            constexpr ::std::size_t right{neighbor_count * granule_bytes};
            if(address < right) [[unlikely]] { return false; }
            auto const end{address + granule_bytes + right};
            if(end > minimum) [[unlikely]]
            {
                auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
                if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) { return false; }
            }
            auto* const shadow{static_cast<::std::uint8_t*>(memory.memtag_shadow.tag_data())};
            if(!shadow) [[unlikely]] { return false; }
            auto const first{address >> 4u};
            auto* const center{shadow + static_cast<::std::size_t>(first)};
            if(*center != 0u) [[unlikely]] { return false; }
            auto& directory{memory.memtag_shadow.allocation_directory()};
            mt::allocation_neighborhood colors{mt::address_width::i64};
            ::std::uint8_t const* reserved_center{};
            unsigned extra_excluded{};
            auto const page{directory.template try_leaf_one_page<neighbor_count, Operation == mt::opcode::reserve>(
                first, reserved_center, extra_excluded)};
            if(!page) [[unlikely]] { return false; }
            if(extra_excluded) [[unlikely]] { colors.forbid_mask(extra_excluded); }
            colors.template forbid_one_granule_neighbors_combined<false>(center, reserved_center);
            ::std::uint16_t word{};
            ::std::size_t entropy_pos{};
            if(!try_peek_buffered_allocation_entropy(word, entropy_pos)) [[unlikely]] { return false; }
            ::std::uint8_t tag{};
            if(!colors.template select_fast<false>(word, tag)) [[unlikely]] { return false; }
            commit_buffered_allocation_entropy(entropy_pos);
            directory.template add_one_to_page_t<Operation != mt::opcode::reserve, false>(page, first, tag);
            if constexpr(Operation != mt::opcode::reserve) { *center = tag; }
            if constexpr(TagStart != 60u && Operation != mt::opcode::reserve)
            {
                if(auto* const hw_base{memory.memtag_shadow.hardware_base()})
                {
                    if constexpr(Operation == mt::opcode::claimz)
                    { mt::hardware_mte::store_tag_zero(hw_base + static_cast<::std::size_t>(address), tag); }
                    else
                    { mt::hardware_mte::store_tag(hw_base + static_cast<::std::size_t>(address), tag); }
                    value = input | (static_cast<::std::uint64_t>(tag) << TagStart);
                    return true;
                }
            }
            if constexpr(Operation == mt::opcode::claimz)
            { ::std::memset(memory.memory_begin + static_cast<::std::size_t>(address), 0, granule_bytes); }
            value = input | (static_cast<::std::uint64_t>(tag) << TagStart);
            return true;
        }
    }

#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
    template<::uwvm2::extension::memtag::opcode Operation, typename Memory>
    [[nodiscard,gnu::always_inline,gnu::target("bmi2,popcnt")]] inline bool try_leaf_adm16_private_one_granule_bmi2(
        Memory const& memory, ::std::uint64_t input, ::std::size_t minimum, ::std::uint64_t& value) noexcept
    {
        namespace mt=::uwvm2::extension::memtag;
        static_assert(Memory::can_mmap);
        static_assert(Operation != mt::opcode::release && Operation != mt::opcode::activate);
        constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64,16u,60u)};
        constexpr ::std::size_t granule_bytes{mt::granule_size}, neighbor_count{mt::allocation_details::reach};
        if(input & (geometry.pointer_tag_mask | (granule_bytes - 1u))) [[unlikely]] { return false; }
        auto const address{input & geometry.address_mask};
        constexpr ::std::size_t right{neighbor_count * granule_bytes};
        if(address < right) [[unlikely]] { return false; }
        auto const end{address + granule_bytes + right};
        if(end > minimum) [[unlikely]]
        {
            auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
            if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) { return false; }
        }
        auto* const shadow{static_cast<::std::uint8_t*>(memory.memtag_shadow.tag_data())};
        if(!shadow) [[unlikely]] { return false; }
        auto const first{address >> 4u};
        auto* const center{shadow + static_cast<::std::size_t>(first)};
        if(*center != 0u) [[unlikely]] { return false; }
        auto& directory{memory.memtag_shadow.allocation_directory()};
        mt::allocation_neighborhood colors{mt::address_width::i64};
        ::std::uint8_t const* reserved_center{};
        unsigned extra_excluded{};
        auto const page{directory.template try_leaf_one_page<neighbor_count, Operation == mt::opcode::reserve>(
            first, reserved_center, extra_excluded)};
        if(!page) [[unlikely]] { return false; }
        if(extra_excluded) [[unlikely]] { colors.forbid_mask(extra_excluded); }
        colors.forbid_one_granule_neighbors_combined_bmi2(center, reserved_center);
        ::std::uint16_t word{};
        ::std::size_t entropy_pos{};
        if(!try_peek_buffered_allocation_entropy(word, entropy_pos)) [[unlikely]] { return false; }
        ::std::uint8_t tag{};
        if(!colors.template select_fast_bmi2<Operation != mt::opcode::reserve>(word, tag)) [[unlikely]] { return false; }
        commit_buffered_allocation_entropy(entropy_pos);
        directory.template add_one_to_page_t<Operation != mt::opcode::reserve, false>(page, first, tag);
        if constexpr(Operation != mt::opcode::reserve) { *center = tag; }
        if constexpr(Operation == mt::opcode::claimz)
        { ::std::memset(memory.memory_begin + static_cast<::std::size_t>(address), 0, granule_bytes); }
        value = input | (static_cast<::std::uint64_t>(tag) << 60u);
        return true;
    }
#endif

    struct private_shadow_slice_tags
    {
        ::std::uint8_t* p;
        ::std::size_t n;
        [[nodiscard,gnu::always_inline]] static bool slice_matches(::std::uint8_t const* s, ::std::size_t len, ::std::uint8_t expected) noexcept
        {
            ::std::uint64_t const rep{static_cast<::std::uint64_t>(expected) * UINT64_C(0x0101010101010101)};
            ::std::size_t i{};
            for(; i + 8u <= len; i += 8u)
            {
                ::std::uint64_t w{};
                ::std::memcpy(&w, s + i, sizeof(w));
                if(w != rep) { return false; }
            }
            if(i + 4u <= len)
            {
                ::std::uint32_t w4{};
                ::std::memcpy(&w4, s + i, sizeof(w4));
                if(w4 != static_cast<::std::uint32_t>(rep)) { return false; }
                i += 4u;
            }
            for(; i != len; ++i)
            {
                if(s[i] != expected) { return false; }
            }
            return true;
        }
        [[nodiscard,gnu::always_inline]] bool matches(::std::uint8_t expected) const noexcept
        {
            return slice_matches(p, n, expected);
        }
        [[gnu::always_inline]] void store(::std::uint8_t tag) const noexcept
        {
            ::std::memset(p, tag, n);
        }
    };

    // Call-free leaf short (1..32 granules) fast path for private ADM16 allocations.
    template<::uwvm2::extension::memtag::opcode Operation, typename Memory, unsigned TagStart = 60u>
    [[nodiscard,gnu::always_inline]] inline bool try_leaf_adm16_private_allocation(
        Memory const& memory, ::std::uint64_t input, ::std::uint64_t length,
        ::std::size_t minimum, ::std::uint64_t& value) noexcept
    {
        namespace mt=::uwvm2::extension::memtag;
        using view_type=mt::shadow_view<::std::uint64_t,false>;
        using tags_type=view_type::short_allocation_tags;
        static_assert(Memory::can_mmap);
        constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64,16u,TagStart)};
        constexpr ::std::size_t granule_bytes{mt::granule_size}, neighbor_count{mt::allocation_details::reach};
        if(!tags_type::supports(input, length)) [[unlikely]] { return false; }
        auto const address{input & geometry.address_mask};
        auto* const shadow{static_cast<::std::uint8_t*>(memory.memtag_shadow.tag_data())};
        if(!shadow) [[unlikely]] { return false; }
        auto const first{address >> 4u};
        auto const count{static_cast<::std::size_t>(length >> 4u)};
        auto* const center{shadow + static_cast<::std::size_t>(first)};
        if constexpr(Operation == mt::opcode::release)
        {
            auto const end{address + length};
            if(end > minimum) [[unlikely]]
            {
                auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
                if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) { return false; }
            }
            auto const input_tag{static_cast<::std::uint8_t>((input >> TagStart) & 15u)};
            auto& directory{memory.memtag_shadow.allocation_directory()};
            if(count == 1u)
            {
                if(!directory.try_release_one_granule_leaf(first, input_tag, center)) [[unlikely]] { return false; }
            }
            else if(count == 2u) [[likely]]
            {
                struct two_granule_tags
                {
                    ::std::uint8_t* p;
                    [[nodiscard,gnu::always_inline]] bool matches(::std::uint8_t expected) const noexcept
                    {
                        ::std::uint16_t cur{};
                        ::std::memcpy(&cur, p, sizeof(cur));
                        return cur == static_cast<::std::uint16_t>(static_cast<::std::uint16_t>(expected) * 0x0101u);
                    }
                    [[gnu::always_inline]] void store(::std::uint8_t tag) const noexcept
                    {
                        ::std::uint16_t const pair{static_cast<::std::uint16_t>(static_cast<::std::uint16_t>(tag) * 0x0101u)};
                        ::std::memcpy(p, &pair, sizeof(pair));
                    }
                };
                if(!directory.try_release_short_leaf(first, 1u, input_tag, two_granule_tags{center})) [[unlikely]]
                { return false; }
            }
            else
            {
                if(!directory.try_release_short_leaf(first, static_cast<unsigned>(count - 1u), input_tag, private_shadow_slice_tags{center, count})) [[unlikely]]
                { return false; }
            }
            if constexpr(TagStart != 60u)
            {
                if(auto* const hw_base{memory.memtag_shadow.hardware_base()})
                { mt::hardware_mte::store_tags_span<false>(hw_base + static_cast<::std::size_t>(address), count, 0u); }
            }
            value = input & ~geometry.pointer_tag_mask;
            return true;
        }
        else if constexpr(Operation == mt::opcode::activate)
        {
            auto const end{address + length};
            if(end > minimum) [[unlikely]]
            {
                auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
                if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) { return false; }
            }
            auto const input_tag{static_cast<::std::uint8_t>((input >> TagStart) & 15u)};
            auto& directory{memory.memtag_shadow.allocation_directory()};
            if(count == 1u)
            {
                if(!directory.try_activate_one_granule(first, input_tag, center)) [[unlikely]] { return false; }
            }
            else
            {
                if(!directory.try_activate_short_leaf(first, static_cast<unsigned>(count - 1u), input_tag, private_shadow_slice_tags{center, count})) [[unlikely]]
                { return false; }
            }
            if constexpr(TagStart != 60u)
            {
                if(auto* const hw_base{memory.memtag_shadow.hardware_base()})
                { mt::hardware_mte::store_tags_span<false>(hw_base + static_cast<::std::size_t>(address), count, input_tag); }
            }
            value = input;
            return true;
        }
        else
        {
            if(input & geometry.pointer_tag_mask) [[unlikely]] { return false; }
            constexpr ::std::size_t right{neighbor_count * granule_bytes};
            if(address < right) [[unlikely]] { return false; }
            auto const end{address + length + right};
            if(end > minimum) [[unlikely]]
            {
                auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
                if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) { return false; }
            }
            if(!private_shadow_slice_tags::slice_matches(center, count, 0u)) [[unlikely]] { return false; }
            auto& directory{memory.memtag_shadow.allocation_directory()};
            mt::allocation_neighborhood colors{mt::address_width::i64};
            auto const page{directory.template try_leaf_short_page<neighbor_count, Operation == mt::opcode::reserve>(first, count,
                [](::std::uint8_t const* p, ::std::size_t n) noexcept
                { return private_shadow_slice_tags::slice_matches(p, n, 0u); },
                [&] [[gnu::always_inline]] (auto left, auto right_s) noexcept { colors.forbid_tags(left, right_s); },
                [&] [[gnu::always_inline]] (::std::span<::std::uint8_t const> sp) noexcept { colors.forbid_tags(sp); })};
            if(!page) [[unlikely]] { return false; }
            if(count == 1u) { colors.template forbid_one_granule_neighbors<false>(center); }
            else
            {
                colors.forbid_tags(::std::span<::std::uint8_t const, neighbor_count>{center - neighbor_count, neighbor_count},
                                   ::std::span<::std::uint8_t const, neighbor_count>{center + count, neighbor_count});
            }
            ::std::uint16_t word{};
            ::std::size_t entropy_pos{};
            if(!try_peek_buffered_allocation_entropy(word, entropy_pos)) [[unlikely]] { return false; }
            ::std::uint8_t tag{};
            if(!colors.template select_fast<false>(word, tag)) [[unlikely]] { return false; }
            commit_buffered_allocation_entropy(entropy_pos);
            auto const last{first + count - 1u};
            if(count == 1u)
            {
                directory.template add_one_to_page_t<Operation != mt::opcode::reserve, false>(page, first, tag);
                if constexpr(Operation != mt::opcode::reserve) { *center = tag; }
            }
            else
            {
                directory.template add_to_page_t<false>(page, {first, last, tag, 0u, Operation != mt::opcode::reserve, false});
                if constexpr(Operation != mt::opcode::reserve) { ::std::memset(center, tag, count); }
            }
            if constexpr(TagStart != 60u && Operation != mt::opcode::reserve)
            {
                if(auto* const hw_base{memory.memtag_shadow.hardware_base()})
                {
                    mt::hardware_mte::store_tags_span<Operation == mt::opcode::claimz>(
                        hw_base + static_cast<::std::size_t>(address), count, tag);
                    value = input | (static_cast<::std::uint64_t>(tag) << TagStart);
                    return true;
                }
            }
            if constexpr(Operation == mt::opcode::claimz)
            { mt::operation_details::zero_memory<false>(memory.memory_begin + static_cast<::std::size_t>(address), static_cast<::std::size_t>(length)); }
            value = input | (static_cast<::std::uint64_t>(tag) << TagStart);
            return true;
        }
    }

#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
    template<::uwvm2::extension::memtag::opcode Operation, typename Memory>
    [[nodiscard,gnu::always_inline,gnu::target("bmi2,popcnt")]] inline bool try_leaf_adm16_private_allocation_bmi2(
        Memory const& memory, ::std::uint64_t input, ::std::uint64_t length,
        ::std::size_t minimum, ::std::uint64_t& value) noexcept
    {
        namespace mt=::uwvm2::extension::memtag;
        using view_type=mt::shadow_view<::std::uint64_t,false>;
        using tags_type=view_type::short_allocation_tags;
        static_assert(Memory::can_mmap);
        static_assert(Operation != mt::opcode::release && Operation != mt::opcode::activate);
        constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64,16u,60u)};
        constexpr ::std::size_t granule_bytes{mt::granule_size}, neighbor_count{mt::allocation_details::reach};
        if(!tags_type::supports(input, length)) [[unlikely]] { return false; }
        auto const address{input & geometry.address_mask};
        auto* const shadow{static_cast<::std::uint8_t*>(memory.memtag_shadow.tag_data())};
        if(!shadow) [[unlikely]] { return false; }
        auto const first{address >> 4u};
        auto const count{static_cast<::std::size_t>(length >> 4u)};
        auto* const center{shadow + static_cast<::std::size_t>(first)};
        if(input & geometry.pointer_tag_mask) [[unlikely]] { return false; }
        constexpr ::std::size_t right{neighbor_count * granule_bytes};
        if(address < right) [[unlikely]] { return false; }
        auto const end{address + length + right};
        if(end > minimum) [[unlikely]]
        {
            auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
            if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) { return false; }
        }
        if(count == 1u)
        {
            if(*center != 0u) [[unlikely]] { return false; }
        }
        else if(count == 2u) [[likely]]
        {
            ::std::uint16_t cur{};
            ::std::memcpy(&cur, center, sizeof(cur));
            if(cur != 0u) [[unlikely]] { return false; }
        }
        else
        {
            if(!private_shadow_slice_tags::slice_matches(center, count, 0u)) [[unlikely]] { return false; }
        }
        auto& directory{memory.memtag_shadow.allocation_directory()};
        mt::allocation_neighborhood colors{mt::address_width::i64};
        auto const page{directory.template try_leaf_short_page<neighbor_count, Operation == mt::opcode::reserve>(first, count,
            [](::std::uint8_t const* p, ::std::size_t n) noexcept
            { return private_shadow_slice_tags::slice_matches(p, n, 0u); },
            [&] [[gnu::always_inline]] (auto left, auto right_s) noexcept { colors.forbid_tags(left, right_s); },
            [&] [[gnu::always_inline]] (::std::span<::std::uint8_t const> sp) noexcept { colors.forbid_tags(sp); })};
        if(!page) [[unlikely]] { return false; }
        if(count == 1u) { colors.forbid_one_granule_neighbors_bmi2(center); }
        else if(count == 2u) [[likely]] { colors.forbid_two_granule_neighbors_bmi2(center); }
        else
        {
            colors.forbid_tags(::std::span<::std::uint8_t const, neighbor_count>{center - neighbor_count, neighbor_count},
                               ::std::span<::std::uint8_t const, neighbor_count>{center + count, neighbor_count});
        }
        ::std::uint16_t word{};
        ::std::size_t entropy_pos{};
        if(!try_peek_buffered_allocation_entropy(word, entropy_pos)) [[unlikely]] { return false; }
        ::std::uint8_t tag{};
        if(!colors.select_fast_bmi2(word, tag)) [[unlikely]] { return false; }
        commit_buffered_allocation_entropy(entropy_pos);
        auto const last{first + count - 1u};
        if(count == 1u)
        {
            directory.template add_one_to_page_t<Operation != mt::opcode::reserve, false>(page, first, tag);
            if constexpr(Operation != mt::opcode::reserve) { *center = tag; }
        }
        else if(count == 2u) [[likely]]
        {
            directory.template add_to_page_t<false>(page, {first, last, tag, 0u, Operation != mt::opcode::reserve, false});
            if constexpr(Operation != mt::opcode::reserve)
            {
                ::std::uint16_t const pair{static_cast<::std::uint16_t>(static_cast<::std::uint16_t>(tag) * 0x0101u)};
                ::std::memcpy(center, &pair, sizeof(pair));
            }
        }
        else
        {
            directory.template add_to_page_t<false>(page, {first, last, tag, 0u, Operation != mt::opcode::reserve, false});
            if constexpr(Operation != mt::opcode::reserve)
            {
                ::std::memset(center, tag, count);
            }
        }
        if constexpr(Operation == mt::opcode::claimz)
        { mt::operation_details::zero_memory<false>(memory.memory_begin + static_cast<::std::size_t>(address), static_cast<::std::size_t>(length)); }
        value = input | (static_cast<::std::uint64_t>(tag) << 60u);
        return true;
    }
#endif

    // Call-free shared ADM16 leaf fast path for 1-granule and 1..32-granule allocations.
    // Acquires shared_tag_gate_ via non-blocking uncontended CAS(0 -> WRITER|PENDING)
    // and unlocks via single release store(0); contended/edge cases fall back to full path.
    template<::uwvm2::extension::memtag::opcode Operation, typename Memory>
    [[nodiscard,gnu::always_inline]] inline bool try_leaf_adm16_shared_one_granule(
        Memory const& memory, ::std::uint64_t input, ::std::uint64_t& value) noexcept
    {
        namespace mt=::uwvm2::extension::memtag;
        static_assert(Memory::can_mmap);
        constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64,16u,60u)};
        constexpr ::std::size_t granule_bytes{mt::granule_size}, neighbor_count{mt::allocation_details::reach};
        if constexpr(Operation == mt::opcode::release)
        {
            if(input & (granule_bytes - 1u)) [[unlikely]] { return false; }
            auto const address{input & geometry.address_mask};
            auto const end{address + granule_bytes};
            auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
            if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) [[unlikely]] { return false; }
            auto* const shadow{static_cast<::std::atomic<::std::uint8_t>*>(memory.memtag_shadow.tag_data())};
            if(!shadow) [[unlikely]] { return false; }
            mt::shared_tag_try_exclusive_guard guard{memory.memtag_shadow.shared_tag_gate()};
            if(!guard) [[unlikely]] { return false; }
            auto const first{address >> 4u};
            auto const input_tag{static_cast<::std::uint8_t>(input >> 60u)};
            if(!memory.memtag_shadow.allocation_directory().try_release_one_granule_atomic_leaf(
                   first, input_tag, shadow + static_cast<::std::size_t>(first))) [[unlikely]]
            { return false; }
            value = input & ~geometry.pointer_tag_mask;
            return true;
        }
        else if constexpr(Operation == mt::opcode::activate)
        {
            if(input & (granule_bytes - 1u)) [[unlikely]] { return false; }
            auto const address{input & geometry.address_mask};
            auto const end{address + granule_bytes};
            auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
            if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) [[unlikely]] { return false; }
            auto* const shadow{static_cast<::std::atomic<::std::uint8_t>*>(memory.memtag_shadow.tag_data())};
            if(!shadow) [[unlikely]] { return false; }
            mt::shared_tag_try_exclusive_guard guard{memory.memtag_shadow.shared_tag_gate()};
            if(!guard) [[unlikely]] { return false; }
            auto const first{address >> 4u};
            auto const input_tag{static_cast<::std::uint8_t>(input >> 60u)};
            if(!memory.memtag_shadow.allocation_directory().try_activate_one_granule_atomic(
                   first, input_tag, shadow + static_cast<::std::size_t>(first))) [[unlikely]]
            { return false; }
            value = input;
            return true;
        }
        else
        {
            if(input & (geometry.pointer_tag_mask | (granule_bytes - 1u))) [[unlikely]] { return false; }
            auto const address{input & geometry.address_mask};
            constexpr ::std::size_t right{neighbor_count * granule_bytes};
            if(address < right) [[unlikely]] { return false; }
            auto const end{address + granule_bytes + right};
            auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
            if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) [[unlikely]] { return false; }
            auto* const shadow{static_cast<::std::atomic<::std::uint8_t>*>(memory.memtag_shadow.tag_data())};
            if(!shadow) [[unlikely]] { return false; }
            mt::shared_tag_try_exclusive_guard guard{memory.memtag_shadow.shared_tag_gate()};
            if(!guard) [[unlikely]] { return false; }
            auto const first{address >> 4u};
            auto* const center{shadow + static_cast<::std::size_t>(first)};
            if(center->load(::std::memory_order_relaxed) != 0u) [[unlikely]] { return false; }
            auto& directory{memory.memtag_shadow.allocation_directory()};
            mt::allocation_neighborhood colors{mt::address_width::i64};
            ::std::uint8_t const* reserved_center{};
            unsigned extra_excluded{};
            auto const page{directory.template try_leaf_one_page<neighbor_count, Operation == mt::opcode::reserve>(
                first, reserved_center, extra_excluded)};
            if(!page) [[unlikely]] { return false; }
            if(extra_excluded) [[unlikely]] { colors.forbid_mask(extra_excluded); }
            if(reserved_center) { colors.template forbid_one_granule_neighbors<false>(reserved_center); }
            {
                unsigned const m0{(1u << center[-5].load(::std::memory_order_relaxed)) | (1u << center[-4].load(::std::memory_order_relaxed))};
                unsigned const m1{(1u << center[-3].load(::std::memory_order_relaxed)) | (1u << center[-2].load(::std::memory_order_relaxed))};
                unsigned const m2{(1u << center[-1].load(::std::memory_order_relaxed)) | (1u << center[1].load(::std::memory_order_relaxed))};
                unsigned const m3{(1u << center[2].load(::std::memory_order_relaxed))  | (1u << center[3].load(::std::memory_order_relaxed))};
                unsigned const m4{(1u << center[4].load(::std::memory_order_relaxed))  | (1u << center[5].load(::std::memory_order_relaxed))};
                colors.forbid_mask((m0 | m1) | (m2 | m3) | m4);
            }
            ::std::uint16_t word{};
            ::std::size_t entropy_pos{};
            if(!try_peek_buffered_allocation_entropy(word, entropy_pos)) [[unlikely]] { return false; }
            ::std::uint8_t tag{};
            if(!colors.template select_fast<false>(word, tag)) [[unlikely]] { return false; }
            commit_buffered_allocation_entropy(entropy_pos);
            directory.template add_one_to_page_t<Operation != mt::opcode::reserve, false>(page, first, tag);
            if constexpr(Operation != mt::opcode::reserve) { center->store(tag, ::std::memory_order_relaxed); }
            if constexpr(Operation == mt::opcode::claimz)
            { mt::operation_details::zero_memory<true>(memory.memory_begin + static_cast<::std::size_t>(address), granule_bytes); }
            value = input | (static_cast<::std::uint64_t>(tag) << 60u);
            return true;
        }
    }

#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
    template<::uwvm2::extension::memtag::opcode Operation, typename Memory>
    [[nodiscard,gnu::always_inline,gnu::target("bmi2,popcnt")]] inline bool try_leaf_adm16_shared_one_granule_bmi2(
        Memory const& memory, ::std::uint64_t input, ::std::uint64_t& value) noexcept
    {
        namespace mt=::uwvm2::extension::memtag;
        static_assert(Memory::can_mmap);
        static_assert(Operation != mt::opcode::release && Operation != mt::opcode::activate);
        constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64,16u,60u)};
        constexpr ::std::size_t granule_bytes{mt::granule_size}, neighbor_count{mt::allocation_details::reach};
        if(input & (geometry.pointer_tag_mask | (granule_bytes - 1u))) [[unlikely]] { return false; }
        auto const address{input & geometry.address_mask};
        constexpr ::std::size_t right{neighbor_count * granule_bytes};
        if(address < right) [[unlikely]] { return false; }
        auto const end{address + granule_bytes + right};
        auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
        if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) [[unlikely]] { return false; }
        auto* const shadow{static_cast<::std::atomic<::std::uint8_t>*>(memory.memtag_shadow.tag_data())};
        if(!shadow) [[unlikely]] { return false; }
        mt::shared_tag_try_exclusive_guard guard{memory.memtag_shadow.shared_tag_gate()};
        if(!guard) [[unlikely]] { return false; }
        auto const first{address >> 4u};
        auto* const center{shadow + static_cast<::std::size_t>(first)};
        if(center->load(::std::memory_order_relaxed) != 0u) [[unlikely]] { return false; }
        auto& directory{memory.memtag_shadow.allocation_directory()};
        mt::allocation_neighborhood colors{mt::address_width::i64};
        ::std::uint8_t const* reserved_center{};
        unsigned extra_excluded{};
        auto const page{directory.template try_leaf_one_page<neighbor_count, Operation == mt::opcode::reserve>(
            first, reserved_center, extra_excluded)};
        if(!page) [[unlikely]] { return false; }
        if(extra_excluded) [[unlikely]] { colors.forbid_mask(extra_excluded); }
        if(reserved_center) { colors.forbid_one_granule_neighbors_bmi2(reserved_center); }
        {
            unsigned const m0{(1u << center[-5].load(::std::memory_order_relaxed)) | (1u << center[-4].load(::std::memory_order_relaxed))};
            unsigned const m1{(1u << center[-3].load(::std::memory_order_relaxed)) | (1u << center[-2].load(::std::memory_order_relaxed))};
            unsigned const m2{(1u << center[-1].load(::std::memory_order_relaxed)) | (1u << center[1].load(::std::memory_order_relaxed))};
            unsigned const m3{(1u << center[2].load(::std::memory_order_relaxed))  | (1u << center[3].load(::std::memory_order_relaxed))};
            unsigned const m4{(1u << center[4].load(::std::memory_order_relaxed))  | (1u << center[5].load(::std::memory_order_relaxed))};
            colors.forbid_mask((m0 | m1) | (m2 | m3) | m4);
        }
        ::std::uint16_t word{};
        ::std::size_t entropy_pos{};
        if(!try_peek_buffered_allocation_entropy(word, entropy_pos)) [[unlikely]] { return false; }
        ::std::uint8_t tag{};
        if(!colors.template select_fast_bmi2<Operation != mt::opcode::reserve>(word, tag)) [[unlikely]] { return false; }
        commit_buffered_allocation_entropy(entropy_pos);
        directory.template add_one_to_page_t<Operation != mt::opcode::reserve, false>(page, first, tag);
        if constexpr(Operation != mt::opcode::reserve) { center->store(tag, ::std::memory_order_relaxed); }
        if constexpr(Operation == mt::opcode::claimz)
        { mt::operation_details::zero_memory<true>(memory.memory_begin + static_cast<::std::size_t>(address), granule_bytes); }
        value = input | (static_cast<::std::uint64_t>(tag) << 60u);
        return true;
    }
#endif

    template<::uwvm2::extension::memtag::opcode Operation, typename Memory>
    [[nodiscard,gnu::always_inline]] inline bool try_leaf_adm16_shared_allocation(
        Memory const& memory, ::std::uint64_t input, ::std::uint64_t length, ::std::uint64_t& value) noexcept
    {
        namespace mt=::uwvm2::extension::memtag;
        using view_type=mt::shadow_view<::std::uint64_t,false>;
        using tags_type=view_type::short_allocation_tags;
        static_assert(Memory::can_mmap);
        constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64,16u,60u)};
        constexpr ::std::size_t granule_bytes{mt::granule_size}, neighbor_count{mt::allocation_details::reach};
        if(!tags_type::supports(input, length)) [[unlikely]] { return false; }
        auto const address{input & geometry.address_mask};
        auto* const shadow{static_cast<::std::atomic<::std::uint8_t>*>(memory.memtag_shadow.tag_data())};
        if(!shadow) [[unlikely]] { return false; }
        auto const first{address >> 4u};
        auto const count{static_cast<::std::size_t>(length >> 4u)};
        auto* const center{shadow + static_cast<::std::size_t>(first)};
        auto match_slice = [&](::std::uint8_t expected) noexcept -> bool
        {
            ::std::size_t i{};
            if constexpr(::std::atomic_ref<::std::uint64_t>::is_always_lock_free)
            {
                constexpr auto align{::std::atomic_ref<::std::uint64_t>::required_alignment};
                if(count >= align)
                {
                    auto const base_addr{reinterpret_cast<::std::uintptr_t>(center)};
                    while(i < count && ((base_addr + i) & (align - 1u)) != 0u)
                    {
                        if(center[i].load(::std::memory_order_relaxed) != expected) { return false; }
                        ++i;
                    }
                    auto const expected_w{static_cast<::std::uint64_t>(expected) * UINT64_C(0x0101010101010101)};
                    while(i + 8u <= count)
                    {
                        auto const w{::std::atomic_ref<::std::uint64_t>(*reinterpret_cast<::std::uint64_t*>(center + i)).load(::std::memory_order_relaxed)};
                        if(w != expected_w) { return false; }
                        i += 8u;
                    }
                }
            }
            for(; i != count; ++i)
            {
                if(center[i].load(::std::memory_order_relaxed) != expected) { return false; }
            }
            return true;
        };
        auto store_slice = [&](::std::uint8_t tag_val) noexcept
        {
            ::std::size_t i{};
            if constexpr(::std::atomic_ref<::std::uint64_t>::is_always_lock_free)
            {
                constexpr auto align{::std::atomic_ref<::std::uint64_t>::required_alignment};
                if(count >= align)
                {
                    auto const base_addr{reinterpret_cast<::std::uintptr_t>(center)};
                    while(i < count && ((base_addr + i) & (align - 1u)) != 0u)
                    { center[i].store(tag_val, ::std::memory_order_relaxed); ++i; }
                    auto const tag_w{static_cast<::std::uint64_t>(tag_val) * UINT64_C(0x0101010101010101)};
                    while(i + 8u <= count)
                    {
                        ::std::atomic_ref<::std::uint64_t>(*reinterpret_cast<::std::uint64_t*>(center + i)).store(tag_w, ::std::memory_order_relaxed);
                        i += 8u;
                    }
                }
            }
            for(; i != count; ++i) { center[i].store(tag_val, ::std::memory_order_relaxed); }
        };
        if constexpr(Operation == mt::opcode::release)
        {
            auto const end{address + length};
            auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
            if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) [[unlikely]] { return false; }
            mt::shared_tag_try_exclusive_guard guard{memory.memtag_shadow.shared_tag_gate()};
            if(!guard) [[unlikely]] { return false; }
            auto const input_tag{static_cast<::std::uint8_t>(input >> 60u)};
            auto& directory{memory.memtag_shadow.allocation_directory()};
            if(count == 1u)
            {
                if(!directory.try_release_one_granule_atomic_leaf(first, input_tag, center)) [[unlikely]] { return false; }
            }
            else
            {
                if(!directory.try_release_short_atomic_leaf(first, static_cast<unsigned>(count - 1u), input_tag, match_slice, store_slice)) [[unlikely]]
                { return false; }
            }
            value = input & ~geometry.pointer_tag_mask;
            return true;
        }
        else if constexpr(Operation == mt::opcode::activate)
        {
            auto const end{address + length};
            auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
            if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) [[unlikely]] { return false; }
            mt::shared_tag_try_exclusive_guard guard{memory.memtag_shadow.shared_tag_gate()};
            if(!guard) [[unlikely]] { return false; }
            auto const input_tag{static_cast<::std::uint8_t>(input >> 60u)};
            auto& directory{memory.memtag_shadow.allocation_directory()};
            if(count == 1u)
            {
                if(!directory.try_activate_one_granule_atomic(first, input_tag, center)) [[unlikely]] { return false; }
            }
            else
            {
                if(!directory.try_activate_short_atomic_leaf(first, static_cast<unsigned>(count - 1u), input_tag, match_slice, store_slice)) [[unlikely]]
                { return false; }
            }
            value = input;
            return true;
        }
        else
        {
            if(input & geometry.pointer_tag_mask) [[unlikely]] { return false; }
            constexpr ::std::size_t right{neighbor_count * granule_bytes};
            if(address < right) [[unlikely]] { return false; }
            auto const end{address + length + right};
            auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
            if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) [[unlikely]] { return false; }
            mt::shared_tag_try_exclusive_guard guard{memory.memtag_shadow.shared_tag_gate()};
            if(!guard) [[unlikely]] { return false; }
            if(!match_slice(0u)) [[unlikely]] { return false; }
            auto& directory{memory.memtag_shadow.allocation_directory()};
            mt::allocation_neighborhood colors{mt::address_width::i64};
            auto const page{directory.template try_leaf_short_page<neighbor_count, Operation == mt::opcode::reserve>(first, count,
                [](::std::uint8_t const* p, ::std::size_t n) noexcept
                { return tags_type::from_committed_slice({const_cast<::std::uint8_t*>(p), n}).matches(0u); },
                [&] [[gnu::always_inline]] (auto left, auto right_s) noexcept { colors.forbid_tags(left, right_s); },
                [&] [[gnu::always_inline]] (::std::span<::std::uint8_t const> sp) noexcept { colors.forbid_tags(sp); })};
            if(!page) [[unlikely]] { return false; }
            {
                unsigned const m0{(1u << center[-5].load(::std::memory_order_relaxed)) | (1u << center[-4].load(::std::memory_order_relaxed))};
                unsigned const m1{(1u << center[-3].load(::std::memory_order_relaxed)) | (1u << center[-2].load(::std::memory_order_relaxed))};
                unsigned const m2{(1u << center[-1].load(::std::memory_order_relaxed)) | (1u << center[count].load(::std::memory_order_relaxed))};
                unsigned const m3{(1u << center[count + 1u].load(::std::memory_order_relaxed)) | (1u << center[count + 2u].load(::std::memory_order_relaxed))};
                unsigned const m4{(1u << center[count + 3u].load(::std::memory_order_relaxed)) | (1u << center[count + 4u].load(::std::memory_order_relaxed))};
                colors.forbid_mask((m0 | m1) | (m2 | m3) | m4);
            }
            ::std::uint16_t word{};
            ::std::size_t entropy_pos{};
            if(!try_peek_buffered_allocation_entropy(word, entropy_pos)) [[unlikely]] { return false; }
            ::std::uint8_t tag{};
            if(!colors.template select_fast<false>(word, tag)) [[unlikely]] { return false; }
            commit_buffered_allocation_entropy(entropy_pos);
            auto const last{first + count - 1u};
            if(count == 1u)
            {
                directory.template add_one_to_page_t<Operation != mt::opcode::reserve, true>(page, first, tag);
                if constexpr(Operation != mt::opcode::reserve) { center->store(tag, ::std::memory_order_relaxed); }
            }
            else
            {
                directory.template add_to_page_t<true>(page, {first, last, tag, 0u, Operation != mt::opcode::reserve, false});
                if constexpr(Operation != mt::opcode::reserve) { store_slice(tag); }
            }
            if constexpr(Operation == mt::opcode::claimz)
            { mt::operation_details::zero_memory<true>(memory.memory_begin + static_cast<::std::size_t>(address), static_cast<::std::size_t>(length)); }
            value = input | (static_cast<::std::uint64_t>(tag) << 60u);
            return true;
        }
    }

#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
    template<::uwvm2::extension::memtag::opcode Operation, typename Memory>
    [[nodiscard,gnu::always_inline,gnu::target("bmi2,popcnt")]] inline bool try_leaf_adm16_shared_allocation_bmi2(
        Memory const& memory, ::std::uint64_t input, ::std::uint64_t length, ::std::uint64_t& value) noexcept
    {
        namespace mt=::uwvm2::extension::memtag;
        using view_type=mt::shadow_view<::std::uint64_t,false>;
        using tags_type=view_type::short_allocation_tags;
        static_assert(Memory::can_mmap);
        static_assert(Operation != mt::opcode::release && Operation != mt::opcode::activate);
        constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64,16u,60u)};
        constexpr ::std::size_t granule_bytes{mt::granule_size}, neighbor_count{mt::allocation_details::reach};
        if(!tags_type::supports(input, length)) [[unlikely]] { return false; }
        auto const address{input & geometry.address_mask};
        auto* const shadow{static_cast<::std::atomic<::std::uint8_t>*>(memory.memtag_shadow.tag_data())};
        if(!shadow) [[unlikely]] { return false; }
        auto const first{address >> 4u};
        auto const count{static_cast<::std::size_t>(length >> 4u)};
        auto* const center{shadow + static_cast<::std::size_t>(first)};
        if(input & geometry.pointer_tag_mask) [[unlikely]] { return false; }
        constexpr ::std::size_t right{neighbor_count * granule_bytes};
        if(address < right) [[unlikely]] { return false; }
        auto const end{address + length + right};
        auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
        if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) [[unlikely]] { return false; }
        mt::shared_tag_try_exclusive_guard guard{memory.memtag_shadow.shared_tag_gate()};
        if(!guard) [[unlikely]] { return false; }
        for(::std::size_t i{}; i != count; ++i)
        {
            if(center[i].load(::std::memory_order_relaxed) != 0u) [[unlikely]] { return false; }
        }
        auto& directory{memory.memtag_shadow.allocation_directory()};
        mt::allocation_neighborhood colors{mt::address_width::i64};
        auto const page{directory.template try_leaf_short_page<neighbor_count, Operation == mt::opcode::reserve>(first, count,
            [](::std::uint8_t const* p, ::std::size_t n) noexcept
            { return tags_type::from_committed_slice({const_cast<::std::uint8_t*>(p), n}).matches(0u); },
            [&] [[gnu::always_inline]] (auto left, auto right_s) noexcept { colors.forbid_tags(left, right_s); },
            [&] [[gnu::always_inline]] (::std::span<::std::uint8_t const> sp) noexcept { colors.forbid_tags(sp); })};
        if(!page) [[unlikely]] { return false; }
        {
            unsigned const m0{(1u << center[-5].load(::std::memory_order_relaxed)) | (1u << center[-4].load(::std::memory_order_relaxed))};
            unsigned const m1{(1u << center[-3].load(::std::memory_order_relaxed)) | (1u << center[-2].load(::std::memory_order_relaxed))};
            unsigned const m2{(1u << center[-1].load(::std::memory_order_relaxed)) | (1u << center[count].load(::std::memory_order_relaxed))};
            unsigned const m3{(1u << center[count + 1u].load(::std::memory_order_relaxed)) | (1u << center[count + 2u].load(::std::memory_order_relaxed))};
            unsigned const m4{(1u << center[count + 3u].load(::std::memory_order_relaxed)) | (1u << center[count + 4u].load(::std::memory_order_relaxed))};
            colors.forbid_mask((m0 | m1) | (m2 | m3) | m4);
        }
        ::std::uint16_t word{};
        ::std::size_t entropy_pos{};
        if(!try_peek_buffered_allocation_entropy(word, entropy_pos)) [[unlikely]] { return false; }
        ::std::uint8_t tag{};
        if(!colors.select_fast_bmi2(word, tag)) [[unlikely]] { return false; }
        commit_buffered_allocation_entropy(entropy_pos);
        auto const last{first + count - 1u};
        if(count == 1u)
        {
            directory.template add_one_to_page_t<Operation != mt::opcode::reserve, true>(page, first, tag);
            if constexpr(Operation != mt::opcode::reserve) { center->store(tag, ::std::memory_order_relaxed); }
        }
        else
        {
            directory.template add_to_page_t<true>(page, {first, last, tag, 0u, Operation != mt::opcode::reserve, false});
            if constexpr(Operation != mt::opcode::reserve)
            {
                for(::std::size_t i{}; i != count; ++i) { center[i].store(tag, ::std::memory_order_relaxed); }
            }
        }
        if constexpr(Operation == mt::opcode::claimz)
        { mt::operation_details::zero_memory<true>(memory.memory_begin + static_cast<::std::size_t>(address), static_cast<::std::size_t>(length)); }
        value = input | (static_cast<::std::uint64_t>(tag) << 60u);
        return true;
    }
#endif

    // Call-free leaf memtag.random for private ADM16 memory: consumes 1 byte
    // from the thread-local entropy buffer identically to next_random_tag.
    template<typename Memory, unsigned TagStart = 60u>
    [[nodiscard,gnu::always_inline]] inline bool try_leaf_adm16_private_random(
        Memory const&, ::std::uint64_t input, ::std::uint64_t& value) noexcept
    {
        namespace mt=::uwvm2::extension::memtag;
        constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64,16u,TagStart)};
        ::std::uint8_t byte{};
        if(!try_buffered_random_byte(byte)) [[unlikely]] { return false; }
        value = (input & ~geometry.pointer_tag_mask) | (static_cast<::std::uint64_t>(byte & 15u) << TagStart);
        return true;
    }

    // Specialized single-granule (16-byte) fast path for private ADM16 allocations:
    // avoids shadow_view/short_allocation_tags wrappers and checks compact page slots directly.
    template<::uwvm2::extension::memtag::opcode Operation, typename Memory, bool UseBmi2 = false, unsigned TagStart = 60u>
    [[nodiscard,gnu::always_inline]] inline bool try_short_adm16_private_one_granule(
        Memory const& memory, ::std::uint64_t input, ::std::size_t minimum, ::std::uint64_t& value) noexcept
    {
        namespace mt=::uwvm2::extension::memtag;
        static_assert(Memory::can_mmap);
        constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64,16u,TagStart)};
        constexpr ::std::size_t granule_bytes{mt::granule_size}, neighbor_count{mt::allocation_details::reach};
        if constexpr(Operation == mt::opcode::activate || Operation == mt::opcode::release)
        {
            if(input & (granule_bytes - 1u)) [[unlikely]] { return false; }
            auto const address{input & geometry.address_mask};
            auto const end{address + granule_bytes};
            if(end > minimum) [[unlikely]]
            {
                auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
                if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) { return false; }
            }
            auto* const shadow{static_cast<::std::uint8_t*>(memory.memtag_shadow.tag_data())};
            if(!shadow) [[unlikely]] { return false; }
            auto const first{address >> 4u};
            auto const input_tag{static_cast<::std::uint8_t>((input >> TagStart) & 15u)};
            auto& directory{memory.memtag_shadow.allocation_directory()};
            if constexpr(Operation == mt::opcode::release)
            {
                ::std::uint8_t parent{};
                auto const prev_tag{shadow[static_cast<::std::size_t>(first)]};
                if(!directory.try_release_one_granule(first, input_tag, shadow + static_cast<::std::size_t>(first), parent))
                { return false; }
                if constexpr(TagStart != 60u)
                {
                    if(auto* const hw_base{memory.memtag_shadow.hardware_base()}; hw_base && prev_tag != parent)
                    { mt::hardware_mte::store_tag(hw_base + static_cast<::std::size_t>(address), parent); }
                }
                else { static_cast<void>(prev_tag); }
                value = (input & ~geometry.pointer_tag_mask) | (static_cast<::std::uint64_t>(parent) << TagStart);
                return true;
            }
            else
            {
                if(!directory.try_activate_one_granule(first, input_tag, shadow + static_cast<::std::size_t>(first)))
                { return false; }
                if constexpr(TagStart != 60u)
                {
                    if(auto* const hw_base{memory.memtag_shadow.hardware_base()})
                    { mt::hardware_mte::store_tag(hw_base + static_cast<::std::size_t>(address), input_tag); }
                }
                value = input;
                return true;
            }
        }
        else
        {
            if(input & (geometry.pointer_tag_mask | (granule_bytes - 1u))) [[unlikely]] { return false; }
            auto const address{input & geometry.address_mask};
            constexpr ::std::size_t right{neighbor_count * granule_bytes};
            if(address < right) [[unlikely]] { return false; }
            auto const end{address + granule_bytes + right};
            if(end > minimum) [[unlikely]]
            {
                auto const bytes{memory.memory_length_p->load(::std::memory_order_acquire)};
                if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) { return false; }
            }
            auto* const shadow{static_cast<::std::uint8_t*>(memory.memtag_shadow.tag_data())};
            if(!shadow) [[unlikely]] { return false; }
            auto const first{address >> 4u};
            auto* const center{shadow + static_cast<::std::size_t>(first)};
            if(*center != 0u) [[unlikely]] { return false; }
            auto& directory{memory.memtag_shadow.allocation_directory()};
            mt::allocation_neighborhood colors{mt::address_width::i64};
            auto page{directory.template visit_indexed_colors_one<neighbor_count>(first,
                [&] [[gnu::always_inline]] (auto left, auto right_s) noexcept { colors.forbid_tags(left, right_s); },
                [&] [[gnu::always_inline]] (::std::uint8_t tag) noexcept { colors.forbid(tag); })};
            if(!page) [[unlikely]]
            {
                bool overlaps{};
                page = directory.template visit_indexed_window<neighbor_count>(first, first,
                    [&] [[gnu::always_inline]] (mt::managed_allocations::extent const& item) noexcept
                    { overlaps |= mt::allocation_details::forbid_extent(colors, item, first, first); });
                if(!page || overlaps)
                {
                    directory.discard_empty_page(page);
                    return false;
                }
            }
            colors.template forbid_one_granule_neighbors<UseBmi2>(center);
            ::std::uint8_t tag{};
            if(!try_buffered_allocation_entropy_if([&] [[gnu::always_inline]] (::std::uint16_t word) noexcept
                { return colors.template select_fast<UseBmi2>(word, tag); })) [[unlikely]]
            {
                directory.discard_empty_page(page);
                return false;
            }
            directory.template add_one_to_page_t<Operation != mt::opcode::reserve>(page, first, tag);
            if constexpr(Operation != mt::opcode::reserve) { *center = tag; }
            if constexpr(TagStart != 60u && Operation != mt::opcode::reserve)
            {
                if(auto* const hw_base{memory.memtag_shadow.hardware_base()})
                {
                    if constexpr(Operation == mt::opcode::claimz)
                    { mt::hardware_mte::store_tag_zero(hw_base + static_cast<::std::size_t>(address), tag); }
                    else
                    { mt::hardware_mte::store_tag(hw_base + static_cast<::std::size_t>(address), tag); }
                    value = input | (static_cast<::std::uint64_t>(tag) << TagStart);
                    return true;
                }
            }
            if constexpr(Operation == mt::opcode::claimz)
            { ::std::memset(memory.memory_begin + static_cast<::std::size_t>(address), 0, granule_bytes); }
            value = input | (static_cast<::std::uint64_t>(tag) << TagStart);
            return true;
        }
    }

    template<::uwvm2::extension::memtag::opcode Operation, typename Memory, unsigned TagStart = 60u>
    [[nodiscard,gnu::always_inline]] inline bool try_short_adm16_private_raw_store(
        Memory const& memory, ::std::uint64_t input, ::std::uint64_t length,
        ::std::size_t minimum, ::std::uint64_t& value) noexcept
    {
        namespace mt=::uwvm2::extension::memtag;
        using view_type=mt::shadow_view<::std::uint64_t,false>;
        static_assert(Memory::can_mmap);
        static_assert(Operation==mt::opcode::store || Operation==mt::opcode::storez ||
                      Operation==mt::opcode::untagstore || Operation==mt::opcode::untagstorez);
        constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64,16u,TagStart)};
        constexpr bool untag{Operation==mt::opcode::untagstore || Operation==mt::opcode::untagstorez};
        constexpr bool zero{Operation==mt::opcode::storez || Operation==mt::opcode::untagstorez};
        if(length > mt::granule_size * 63u) { return false; }
        auto const address{input & geometry.address_mask};
        auto const end{address + length};
        auto bytes{minimum};
        if(end > minimum)
        {
            bytes=memory.memory_length_p->load(::std::memory_order_acquire);
            if(end > bytes || bytes > memory.memtag_shadow.prepared_memory_bytes()) { return false; }
        }
        auto* const shadow{static_cast<::std::uint8_t*>(memory.memtag_shadow.tag_data())};
        if(!shadow) { return false; }
        auto const result_value{untag ? (input & ~geometry.pointer_tag_mask) : input};
        if(length != 0u)
        {
            auto const first{static_cast<::std::size_t>(address >> 4u)};
            auto const last{static_cast<::std::size_t>((address + length - 1u) >> 4u)};
            auto& directory{memory.memtag_shadow.allocation_directory()};
            if(!directory.empty())
            {
                constexpr auto reach{mt::allocation_details::reach};
                auto const win_lo{first >= reach ? static_cast<::std::uint64_t>(first) - reach : 0u};
                auto const win_hi{static_cast<::std::uint64_t>(last) + reach};
                if(!directory.has_no_extent_in_window(win_lo, win_hi)) [[unlikely]]
                {
                    auto const granule_count{static_cast<::std::size_t>((bytes/mt::granule_size)+static_cast<::std::uint64_t>((bytes&(mt::granule_size-1u))!=0u))};
                    auto const view{view_type{shadow,granule_count,bytes,
                        memory.memtag_shadow.hardware_base(),nullptr,geometry.address_mask,geometry.start_bit}};
                    ::std::uint64_t const args[2]{input,length};
                    if(!mt::allows_raw_write(directory,memory.memtag_shadow.hardware_selected(),Operation,
                                             ::std::span<::std::uint64_t const>{args,2u},view,0u))
                    { return false; }
                }
            }
            auto const count{last - first + 1u};
            auto const slice{view_type::short_allocation_tags::from_committed_slice({shadow + first, count})};
            if(!slice) { return false; }
            auto const color{untag ? ::std::uint8_t{0u} : static_cast<::std::uint8_t>((input >> TagStart) & 15u)};
            slice.store(color);
            bool hw_zeroed{false};
            if constexpr(TagStart != 60u)
            {
                if(auto* const hw_base{memory.memtag_shadow.hardware_base()})
                {
                    if constexpr(zero)
                    {
                        if((address & 15u) == 0u && (length & 15u) == 0u)
                        {
                            mt::hardware_mte::store_tags_span<true>(hw_base + first * mt::granule_size, count, color);
                            hw_zeroed = true;
                        }
                        else
                        {
                            mt::hardware_mte::store_tags_span<false>(hw_base + first * mt::granule_size, count, color);
                        }
                    }
                    else
                    {
                        mt::hardware_mte::store_tags_span<false>(hw_base + first * mt::granule_size, count, color);
                    }
                }
            }
            if constexpr(zero)
            {
                if(!hw_zeroed)
                {
                    auto* dst{memory.memory_begin + static_cast<::std::size_t>(address)};
                    if constexpr(TagStart != 60u)
                    {
                        if(memory.memtag_shadow.hardware_active())
                        { dst = mt::hardware_mte::tagged_pointer(dst, color); }
                    }
                    ::std::memset(dst, 0, static_cast<::std::size_t>(length));
                }
            }
            else { static_cast<void>(hw_zeroed); }
        }
        value = result_value;
        return true;
    }

    // Compiled private lifecycle instructions carry a fixed opcode and two
    // Wasm operands. A cached native draw can share the validation/commit
    // snapshot. Journal callbacks and OS refills must run after the pin ends.
    template<::uwvm2::extension::memtag::opcode Operation, ::std::unsigned_integral Address, typename Memory>
    [[nodiscard,gnu::always_inline]] inline auto execute_private_allocation(
        Memory const& memory,Address input,Address length) noexcept
        -> ::uwvm2::extension::memtag::operation_result<Address>
    {
        namespace mt=::uwvm2::extension::memtag;
        static_assert(mt::is_allocation_operation(Operation));
        using result_type=mt::operation_result<Address>;
        // An owner mismatch has the same runtime-invariant classification as
        // invalid_owner in the general bridge, including for direct ABI users.
        auto const make_view{memory.memtag_shadow.template private_view_factory<Address>()};
        if(!make_view) [[unlikely]]
        { return {.error=mt::operation_error::managed_state_required}; }

        constexpr auto descriptor{mt::find_instruction(static_cast<unsigned>(Operation))};
        constexpr bool randomizes{descriptor->randomizes_tag};
        bool have_word{};
        ::std::uint16_t word{};
        unsigned attempts{};
        for(;;)
        {
            bool needs_refill{}, retry{};
            // Keep the view and its exact range in the typed native bridge.
            // In particular, a successful release needs only the returned address.
            auto const result{details::with_snapshot(memory,[&] [[gnu::always_inline]] (::std::span<::std::byte> data) noexcept
            {
                auto const view{(*make_view)(data.size())};
                auto entropy=[&](::std::uint16_t& out) noexcept
                {
                    if(!have_word && !try_buffered_allocation_entropy(word))
                    { needs_refill=true; return false; }
                    out=word;
                    return true;
                };
                return mt::allocation_details::transition(memory.memtag_shadow.allocation_directory(),
                    memory.memtag_shadow.hardware_selected(),::std::integral_constant<mt::opcode,Operation>{},
                    input,length,data,view,entropy,retry);
            })};
            if constexpr(!randomizes) { return result; }
            if(needs_refill) [[unlikely]]
            {
                ::std::uint8_t low{},high{};
                if(!next_random_tag(low) || !next_random_tag(high))
                { return result_type{.error=mt::operation_error::allocation_entropy}; }
                word=static_cast<::std::uint16_t>(low | (unsigned(high) << 8u));
                have_word=true;
                continue;
            }
            if(!retry) [[likely]] { return result; }
            have_word=false;
            if(++attempts==16u) { return result_type{.error=mt::operation_error::allocation_entropy}; }
        }
    }

    namespace details
    {
#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
        template<::uwvm2::extension::memtag::opcode Operation, ::std::unsigned_integral Address>
        [[nodiscard,gnu::target("bmi2,popcnt"),gnu::noinline]] inline bool try_short_shared_transition_bmi2(
            ::uwvm2::extension::memtag::managed_allocations& directory,
            Address input, Address length, ::std::span<::std::byte> data,
            ::uwvm2::extension::memtag::shadow_view<Address,true> const& view,
            ::std::atomic<::std::uint8_t>* raw_tags, Address& value) noexcept
        {
            auto buffered_entropy{[] [[gnu::always_inline]] (auto&& accept) noexcept { return try_buffered_allocation_entropy_if(accept); }};
            return ::uwvm2::extension::memtag::allocation_details::try_short_shared_transition<
                Operation, Address, decltype(buffered_entropy), true>(
                directory,input,length,data,view,raw_tags,buffered_entropy,value);
        }
#endif
    }

    template<bool Enabled, ::std::unsigned_integral Address, bool Shared, typename Memory,
        typename Random=decltype(&next_random_tag), typename Operation=::uwvm2::extension::memtag::opcode>
    [[nodiscard]] inline execution_result<Address> execute(
        Memory const& memory, Operation selected,
        ::std::span<Address const> arguments,Random random_source=&next_random_tag) noexcept
    {
        namespace mt = ::uwvm2::extension::memtag;
        mt::opcode const operation{selected};
        using view_type = mt::shadow_view<Address,Shared>;
        execution_result<Address> result{};
        auto const* descriptor{mt::find_instruction(static_cast<::std::uint32_t>(operation))};
        if(descriptor == nullptr)
        { result.operation.error=mt::operation_error::unknown_opcode; return result; }
        if(arguments.size()!=descriptor->operand_count)
        { result.operation.error=mt::operation_error::wrong_arity; return result; }
        if(operation==mt::opcode::add)
        { result.operation.error=mt::operation_error::undefined_placeholder; return result; }
        if constexpr(Enabled)
        {
            if(!memory.memtag_shadow.enabled() || !details::configured<Address,Shared>(memory))
            { result.error=bridge_error::invalid_owner; return result; }
        }
        ::std::uint8_t random{};
        auto generator{[&]() noexcept { return random; }};
        if constexpr(!Enabled)
        {
            // Disabled identity/query operations do not inspect the owner or its
            // shadow. The z instructions still have required zero-fill effects.
            if(!Shared || !descriptor->zeroes_memory) { return execute_untagged<Address,Shared>(memory,*descriptor,arguments); }
        }
        if constexpr(Enabled)
        {
            constexpr bool default_rng{::std::is_same_v<::std::decay_t<Random>, decltype(&next_random_tag)>};
            bool const use_buffered_rng{default_rng && [&]() noexcept
            {
                if constexpr(default_rng) { return random_source == &next_random_tag; }
                else { return false; }
            }()};
            bool const random_store{operation==mt::opcode::randomstore || operation==mt::opcode::randomstorez};
            bool const managed{mt::is_allocation_operation(operation)};
            if(managed && use_buffered_rng)
            {
                bool have_word{};
                ::std::uint16_t word{};
                unsigned attempts{};
                for(;;)
                {
                    bool needs_refill{}, retry{};
                    result.operation=details::with_snapshot(memory,[&](::std::span<::std::byte> data) noexcept
                    {
                        return memory.memtag_shadow.template with_shared_tag_lease<Shared,true>([&]() noexcept -> mt::operation_result<Address>
                        {
                            auto const view{memory.memtag_shadow.template view_under_tag_lease<Address,Shared>(data.size())};
                            if constexpr(Shared && !::std::is_same_v<Operation, mt::opcode>)
                            {
                                if constexpr(mt::is_allocation_operation(Operation::value))
                                {
                                    if(!have_word && !memory.memtag_shadow.hardware_selected())
                                    {
                                        Address short_value{};
                                        auto* const raw_tags{static_cast<::std::atomic<::std::uint8_t>*>(memory.memtag_shadow.tag_data())};
#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
                                        if constexpr(Operation::value != mt::opcode::activate && Operation::value != mt::opcode::release)
                                        {
                                            if(mt::software_x86::host_features.bmi2_popcnt) [[likely]]
                                            {
                                                if(details::try_short_shared_transition_bmi2<Operation::value>(
                                                    memory.memtag_shadow.allocation_directory(),arguments[0],arguments[1],
                                                    data,view,raw_tags,short_value))
                                                { return mt::operation_result<Address>{.value = short_value}; }
                                                goto shared_short_miss;
                                            }
                                        }
#endif
                                        {
                                            auto buffered_entropy{[] [[gnu::always_inline]] (auto&& accept) noexcept { return try_buffered_allocation_entropy_if(accept); }};
                                            if(mt::allocation_details::try_short_shared_transition<Operation::value>(
                                                memory.memtag_shadow.allocation_directory(),arguments[0],arguments[1],data,view,
                                                raw_tags,buffered_entropy,short_value))
                                            { return mt::operation_result<Address>{.value = short_value}; }
                                        }
#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
                                    shared_short_miss:;
#endif
                                    }
                                }
                            }
                            auto entropy=[&](::std::uint16_t& out) noexcept
                            {
                                if(!have_word && !try_buffered_allocation_entropy(word))
                                { needs_refill=true; return false; }
                                out=word;
                                return true;
                            };
                            return mt::allocation_details::transition(memory.memtag_shadow.allocation_directory(),
                                memory.memtag_shadow.hardware_selected(),selected,arguments[0],arguments[1],data,view,entropy,retry);
                        });
                    });
                    if(!descriptor->randomizes_tag) { return result; }
                    if(needs_refill) [[unlikely]]
                    {
                        ::std::uint8_t low{}, high{};
                        if(!next_random_tag(low) || !next_random_tag(high))
                        {
                            result.error=bridge_error::entropy_unavailable;
                            result.operation.error=mt::operation_error::allocation_entropy;
                            return result;
                        }
                        word=static_cast<::std::uint16_t>(low | (unsigned(high) << 8u));
                        have_word=true;
                        continue;
                    }
                    if(!retry) [[likely]] { return result; }
                    have_word=false;
                    if(++attempts==16u)
                    {
                        result.error=bridge_error::entropy_unavailable;
                        result.operation.error=mt::operation_error::allocation_entropy;
                        return result;
                    }
                }
            }
            bool have_fast_random{};
            if((operation==mt::opcode::random || random_store) && use_buffered_rng)
            {
                ::std::uint16_t word{};
                if(try_buffered_allocation_entropy(word))
                {
                    random = static_cast<::std::uint8_t>(word);
                    have_fast_random = true;
                }
            }
            if((random_store && !have_fast_random) || managed)
            {
                // Validate before consuming entropy, then release the pin before
                // a potentially blocking OS entropy refill. Recheck on execution:
                // memory.grow may relocate between these two snapshots.
                result.operation.access=details::with_snapshot(memory,[&](::std::span<::std::byte> data) noexcept
                {
                    return memory.memtag_shadow.template view<Address,Shared>(data.size()).bounds(
                        arguments[0],0u,static_cast<::std::uint64_t>(arguments[1]));
                });
                if(!result.operation.access)
                { result.operation.error=mt::operation_error::memory_access; return result; }
            }
            if(managed)
            {
                // Scope every attempt separately. Entropy may refill from the OS,
                // and a checkpoint hook may acquire its journal mutex.
                if(!arguments[1] || (arguments[0] % mt::granule_size) ||
                    (arguments[1] % mt::granule_size))
                { result.operation.error=mt::operation_error::invalid_allocation; return result; }
                for(unsigned attempt{}; attempt != 16u; ++attempt)
                {
                    ::std::uint8_t low{}, high{};
                    if(descriptor->randomizes_tag && (!random_source(low) || !random_source(high)))
                    {
                        result.error=bridge_error::entropy_unavailable;
                        result.operation.error=mt::operation_error::allocation_entropy;
                        return result;
                    }
                    auto const word{static_cast<::std::uint16_t>(low | (unsigned(high) << 8u))};
                    bool retry{};
                    result.operation=details::with_snapshot(memory,[&](::std::span<::std::byte> data) noexcept
                    {
                        return memory.memtag_shadow.template with_shared_tag_lease<Shared,true>([&]() noexcept
                        {
                            return mt::transition_allocation(memory.memtag_shadow.allocation_directory(),
                                memory.memtag_shadow.hardware_selected(),selected,arguments,data,
                                memory.memtag_shadow.template view_under_tag_lease<Address,Shared>(data.size()),word,retry);
                        });
                    });
                    if(!retry) { return result; }
                }
                result.error=bridge_error::entropy_unavailable;
                result.operation.error=mt::operation_error::allocation_entropy;
                return result;
            }
            if((operation==mt::opcode::random || random_store) && !have_fast_random)
            {
                if(!random_source(random)) { result.error=bridge_error::entropy_unavailable; return result; }
            }
        }
        result.operation=details::with_snapshot(memory,[&](::std::span<::std::byte> data) noexcept
        {
            auto operation_body{[&]() noexcept
            {
                if constexpr(Enabled)
                {
                    auto const view{memory.memtag_shadow.template view_under_tag_lease<Address,Shared>(data.size())};
                    if(descriptor->writes_allocation_tags && !mt::allows_raw_write(memory.memtag_shadow.allocation_directory(),
                        memory.memtag_shadow.hardware_selected(),operation,arguments,view,random))
                    { return mt::operation_result<Address>{.error=mt::operation_error::allocation_conflict}; }
                    return mt::execute_operation<true,Address,Shared>(operation,arguments,data,view,generator);
                }
                else
                {
                    return mt::execute_operation<false,Address,Shared>(
                        operation,arguments,data,view_type{nullptr,0u,0u},generator,
                        static_cast<Address>(memory.memtag_shadow.address_mask()));
                }
            }};
            if constexpr(Shared)
            {
                if constexpr(Enabled)
                {
                    if(descriptor->writes_allocation_tags)
                    { return memory.memtag_shadow.template with_shared_tag_lease<true,true>(operation_body); }
                    if(descriptor->reads_allocation_tags)
                    { return memory.memtag_shadow.template with_shared_tag_lease<true>(operation_body); }
                }
                else if(descriptor->zeroes_memory)
                {
                    // An explicit identity-mode zero on a tagged owner still
                    // writes bytes; it cannot race a live allocation-tag change.
                    return memory.memtag_shadow.template with_shared_tag_lease<true>(operation_body);
                }
            }
            return operation_body();
        });
        return result;
    }
}
#ifndef UWVM_MODULE
# include <uwvm2/utils/macro/pop_macros.h>
#endif
