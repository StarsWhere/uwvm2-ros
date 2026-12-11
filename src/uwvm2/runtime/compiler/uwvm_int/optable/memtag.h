/*************************************************************
 * UlteSoft WebAssembly Virtual Machine (Version 2)          *
 * Copyright (c) 2025-present UlteSoft. All rights reserved. *
 * Licensed under the APL-2.0 License (see LICENSE file).    *
 *************************************************************/
#pragma once
#ifndef UWVM_MODULE
# include <uwvm2/runtime/compiler/shared/interpreter_adm_guard.h>
#include <array>
# include <atomic>
# include <bit>
# include <concepts>
# include <cstddef>
# include <cstdint>
# include <cstring>
# include <span>
# include <limits>
# include <type_traits>
# include <uwvm2/extension/adm/types.h>
# include <uwvm2/utils/macro/push_macros.h>
# include <uwvm2/runtime/compiler/uwvm_int/macro/push_macros.h>
# include <uwvm2/uwvm/runtime/macro/push_macros.h>
# include <uwvm2/runtime/memtag/impl.h>
# include "define.h"
# include "storage.h"
# include "memory64.h"
#endif
#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif
#if defined(UWVM_RUNTIME_UWVM_INTERPRETER)
UWVM_MODULE_EXPORT namespace uwvm2::runtime::compiler::uwvm_int::optable
{
    namespace memtag_details
    {
        enum class scalar_policy : unsigned
        {
            enforcing,
            adm16_enforcing,
            adm16_enforcing_local,
            adm16_enforcing_local_disp,
            adm16_enforcing_local2,
            adm16_enforcing_local2_disp,
            adm16_hw,
            adm16_hw_local,
            adm16_hw_local_disp,
            adm16_hw_local2,
            adm16_hw_local2_disp,
            synchronous_log,
            software_async,
            adm16_software_async,
            generic,
            adm,
            adm16_live,
            adm16_live_local,
            adm16_live_local_disp,
            adm16_live_local2,
            adm16_live_local2_disp,
            adm16_const_verified_load
        };
        using native_memory_t = ::uwvm2::object::memory::linear::native_memory_t;
        using action_t = void(*)(native_memory_t const&, ::std::byte*&, ::std::uint64_t) noexcept;

        template<typename Value>
        inline Value pop(::std::byte*& stack) noexcept
        {
            // [validated operand prefix][complete Value] <- stack
            // The typed emitter materializes all cached operands before entry.
            stack -= sizeof(Value);
            Value value{};
            ::std::memcpy(::std::addressof(value),stack,sizeof(Value));
            return value;
        }
        template<typename Value>
        inline void push(::std::byte*& stack,Value const& value) noexcept
        {
            // [validated operand prefix][reserved result slot] frame end
            ::std::memcpy(stack,::std::addressof(value),sizeof(Value));
            stack += sizeof(Value);
        }
        [[noreturn]] UWVM_NOINLINE UWVM_GNU_COLD inline void operation_failed(
            unsigned bridge, unsigned operation) noexcept
        {
            if(trap_memtag_operation_func != nullptr) { trap_memtag_operation_func(bridge,operation); }
            ::fast_io::fast_terminate(); // Missing/returning trap callback is a host invariant violation.
        }
        [[noreturn]] UWVM_NOINLINE UWVM_GNU_COLD inline void access_failed(
            native_memory_t const& memory, ::std::uint64_t raw, ::std::uint64_t offset, ::std::size_t bytes,
            ::uwvm2::extension::memtag::access_result const& failure) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            if(failure.error==mt::access_error::tag_mismatch)
            {
                if(trap_memtag_func != nullptr)
                { trap_memtag_func(memory.diagnostic_owner_memory_index,raw,failure.mismatch_granule,
                                   failure.pointer_tag,failure.allocation_tag); }
                ::fast_io::fast_terminate();
            }
            if(failure.error!=mt::access_error::out_of_bounds)
            { operation_failed(static_cast<unsigned>(::uwvm2::runtime::memtag::bridge_error::invalid_owner),
                               static_cast<unsigned>(mt::operation_error::memory_access)); }
            // Diagnostic snapshot only, after the operation pin has released.
            auto const memory_bytes{static_cast<::std::size_t>(memory.get_page_size()) << memory.custom_page_size_log2};
            details::memory_oob_terminate(memory,offset,{.offset=failure.address,.offset_65_bit=false},memory_bytes,bytes);
        }
        template<bool Enabled, ::std::unsigned_integral Address, bool Shared, bool UntaggedOwner=false>
        inline void instruction(native_memory_t const& memory,::std::byte*& stack,::std::uint64_t immediate) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            auto const operation{static_cast<mt::opcode>(immediate)};
            auto const* descriptor{mt::find_instruction(static_cast<::std::uint32_t>(operation))};
            if(descriptor==nullptr)
            { operation_failed(0u,static_cast<unsigned>(mt::operation_error::unknown_opcode)); }
            ::std::array<Address,4u> values{};
            for(auto count{descriptor->operand_count};count!=0u;--count)
            { values[count-1u]=pop<Address>(stack); }
            auto const result{[&]() noexcept
            {
                if constexpr(UntaggedOwner)
                {
                    static_assert(!Enabled);
                    return ::uwvm2::runtime::memtag::execute_untagged<Address,Shared>(
                        memory,*descriptor,{values.data(),descriptor->operand_count});
                }
                else { return ::uwvm2::runtime::memtag::execute<Enabled,Address,Shared>(
                    memory,operation,{values.data(),descriptor->operand_count}); }
            }()};
            if(!result)
            {
                if(result.operation.error==mt::operation_error::memory_access)
                {
                    auto const bytes{descriptor->operand_count>1u ? static_cast<::std::uint64_t>(values[1]) : 1u};
                    constexpr auto maximum{::std::numeric_limits<::std::size_t>::max()};
                    access_failed(memory,values[0],0u,bytes>maximum ? maximum : static_cast<::std::size_t>(bytes),
                                  result.operation.access);
                }
                operation_failed(static_cast<unsigned>(result.error),static_cast<unsigned>(result.operation.error));
            }
            if(descriptor->result_count!=0u) { push(stack,result.operation.value); }
        }

        // Pure bit/geometry ADM16 (64-bit, 16 ignored bits, tag at bit TagStart) ops:
        // zero snapshot, zero descriptor lookup, zero TLS access_checks touch.
        template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
        inline void instruction_adm16_pure(native_memory_t const&, ::std::byte*& stack, ::std::uint64_t) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64, 16u, TagStart)};
            if constexpr(Operation == mt::opcode::extract)
            {
                auto const p{pop<::std::uint64_t>(stack)};
                push<::std::uint64_t>(stack, (p >> TagStart) & 15u);
            }
            else if constexpr(Operation == mt::opcode::untag)
            {
                auto const p{pop<::std::uint64_t>(stack)};
                push<::std::uint64_t>(stack, p & ~geometry.pointer_tag_mask);
            }
            else if constexpr(Operation == mt::opcode::insert)
            {
                auto const tag{pop<::std::uint64_t>(stack)};
                auto const p{pop<::std::uint64_t>(stack)};
                push<::std::uint64_t>(stack, (p & ~geometry.pointer_tag_mask) | ((tag & 15u) << TagStart));
            }
            else if constexpr(Operation == mt::opcode::copy)
            {
                auto const src{pop<::std::uint64_t>(stack)};
                auto const dst{pop<::std::uint64_t>(stack)};
                push<::std::uint64_t>(stack, (dst & ~geometry.pointer_tag_mask) | (src & geometry.pointer_tag_mask));
            }
            else if constexpr(Operation == mt::opcode::sub)
            {
                auto const rhs{pop<::std::uint64_t>(stack)};
                auto const lhs{pop<::std::uint64_t>(stack)};
                push<::std::uint64_t>(stack, (lhs & geometry.address_mask) - (rhs & geometry.address_mask));
            }
            else if constexpr(Operation == mt::opcode::hint)
            {
                auto const delta{pop<::std::uint64_t>(stack)};
                auto const base{pop<::std::uint64_t>(stack)};
                auto const dst{pop<::std::uint64_t>(stack)};
                auto const tag{(((base >> TagStart) + delta) & 15u) << TagStart};
                push<::std::uint64_t>(stack, (dst & ~geometry.pointer_tag_mask) | tag);
            }
        }

#if defined(UWVM_SUPPORT_MMAP)
        template<unsigned TagStart = 60u>
        inline void instruction_adm16_load(native_memory_t const& memory, ::std::byte*& stack, ::std::uint64_t minimum) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64, 16u, TagStart)};
            auto const raw{pop<::std::uint64_t>(stack)};
            auto const address{raw & geometry.address_mask};
            if(address < minimum) [[likely]]
            {
                auto const* const tags{static_cast<::std::uint8_t const*>(memory.memtag_shadow.tag_data())};
                auto const tag{static_cast<::std::uint64_t>(tags[static_cast<::std::size_t>(address >> 4u)] & 15u)};
                push<::std::uint64_t>(stack, (raw & ~geometry.pointer_tag_mask) | (tag << TagStart));
                return;
            }
            auto const length{memory.memory_length_p->load(::std::memory_order_acquire)};
            if(address < length && length <= memory.memtag_shadow.prepared_memory_bytes()) [[likely]]
            {
                auto const* const tags{static_cast<::std::uint8_t const*>(memory.memtag_shadow.tag_data())};
                auto const tag{static_cast<::std::uint64_t>(tags[static_cast<::std::size_t>(address >> 4u)] & 15u)};
                push<::std::uint64_t>(stack, (raw & ~geometry.pointer_tag_mask) | (tag << TagStart));
                return;
            }
            push<::std::uint64_t>(stack, raw);
            instruction<true, ::std::uint64_t, false>(memory, stack, static_cast<::std::uint64_t>(mt::opcode::load));
        }

        template<unsigned TagStart = 60u>
        inline void instruction_adm16_random(native_memory_t const& memory, ::std::byte*& stack, ::std::uint64_t) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            auto const raw{pop<::std::uint64_t>(stack)};
            ::std::uint64_t value{};
            if(::uwvm2::runtime::memtag::try_leaf_adm16_private_random<native_memory_t, TagStart>(memory, raw, value)) [[likely]]
            {
                push<::std::uint64_t>(stack, value);
                return;
            }
            push<::std::uint64_t>(stack, raw);
            instruction<true, ::std::uint64_t, false>(memory, stack, static_cast<::std::uint64_t>(mt::opcode::random));
        }

        template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
        inline void instruction_adm16_raw_store(native_memory_t const& memory, ::std::byte*& stack, ::std::uint64_t minimum) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            auto const length{pop<::std::uint64_t>(stack)};
            auto const input{pop<::std::uint64_t>(stack)};
            ::std::uint64_t value{};
            if(::uwvm2::runtime::memtag::try_short_adm16_private_raw_store<Operation, native_memory_t, TagStart>(
                   memory, input, length, static_cast<::std::size_t>(minimum), value)) [[likely]]
            {
                if constexpr(Operation == mt::opcode::untagstore || Operation == mt::opcode::untagstorez)
                { push<::std::uint64_t>(stack, value); }
                return;
            }
            push<::std::uint64_t>(stack, input);
            push<::std::uint64_t>(stack, length);
            instruction<true, ::std::uint64_t, false>(memory, stack, static_cast<::std::uint64_t>(Operation));
        }

# if defined(__clang__) && defined(__linux__) && defined(__x86_64__)
#  if __has_cpp_attribute(clang::preserve_all)
#   define UWVM_INT_MEMTAG_HELPER_ATTR __attribute__((preserve_all))
#  else
#   define UWVM_INT_MEMTAG_HELPER_ATTR
#  endif
# elif defined(__clang__) && defined(__aarch64__)
#  if __has_cpp_attribute(clang::preserve_most)
#   define UWVM_INT_MEMTAG_HELPER_ATTR __attribute__((preserve_most))
#  else
#   define UWVM_INT_MEMTAG_HELPER_ATTR
#  endif
# else
#  define UWVM_INT_MEMTAG_HELPER_ATTR
# endif

        template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
        [[nodiscard, gnu::noinline, gnu::cold]] UWVM_INT_MEMTAG_HELPER_ATTR inline ::std::uint64_t adm16_alloc_slow_val(
            native_memory_t const& memory, ::std::uint64_t input,
            ::std::uint64_t length, ::std::size_t minimum) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            ::std::uint64_t value{};
            if(length == mt::granule_size)
            {
                if(::uwvm2::runtime::memtag::try_short_adm16_private_one_granule<Operation, native_memory_t, false, TagStart>(
                       memory, input, minimum, value))
                { return value; }
            }
            else if(::uwvm2::runtime::memtag::try_short_adm16_private_allocation<Operation, native_memory_t, false, TagStart>(
                        memory, input, length, minimum, value))
            { return value; }
            if(::uwvm2::runtime::memtag::try_medium_adm16_private_allocation<Operation, native_memory_t, TagStart>(
                   memory, input, length, minimum, value))
            { return value; }
            auto const result{::uwvm2::runtime::memtag::execute_private_allocation<Operation>(memory, input, length)};
            if(!result) [[unlikely]]
            {
                if(result.error == mt::operation_error::memory_access)
                {
                    constexpr auto maximum{::std::numeric_limits<::std::size_t>::max()};
                    access_failed(memory, input, 0u, length > maximum ? maximum : static_cast<::std::size_t>(length), result.access);
                }
                operation_failed(0u, static_cast<unsigned>(result.error));
            }
            return result.value;
        }

        [[nodiscard, gnu::noinline, gnu::cold]] UWVM_INT_MEMTAG_HELPER_ATTR inline ::std::uint64_t adm16_load_slow_val(
            native_memory_t const& memory, ::std::uint64_t raw) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            ::std::uint64_t const args_arr[1]{raw};
            auto const result{::uwvm2::runtime::memtag::execute<true, ::std::uint64_t, false>(
                memory, mt::opcode::load, ::std::span<::std::uint64_t const>{args_arr, 1u})};
            if(!result) [[unlikely]]
            {
                if(result.operation.error == mt::operation_error::memory_access)
                { access_failed(memory, raw, 0u, 1u, result.operation.access); }
                operation_failed(static_cast<unsigned>(result.error), static_cast<unsigned>(result.operation.error));
            }
            return result.operation.value;
        }

        template<unsigned TagStart = 60u>
        [[nodiscard, gnu::noinline]] UWVM_INT_MEMTAG_HELPER_ATTR inline ::std::uint64_t adm16_random_val(
            native_memory_t const& memory, ::std::uint64_t raw) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            ::std::uint64_t value{};
            if(::uwvm2::runtime::memtag::try_leaf_adm16_private_random<native_memory_t, TagStart>(memory, raw, value)) [[likely]]
            { return value; }
            ::std::uint64_t const args_arr[1]{raw};
            auto const result{::uwvm2::runtime::memtag::execute<true, ::std::uint64_t, false>(
                memory, mt::opcode::random, ::std::span<::std::uint64_t const>{args_arr, 1u})};
            if(!result) [[unlikely]]
            { operation_failed(static_cast<unsigned>(result.error), static_cast<unsigned>(result.operation.error)); }
            return result.operation.value;
        }

        template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
        [[nodiscard, gnu::noinline]] UWVM_INT_MEMTAG_HELPER_ATTR inline ::std::uint64_t adm16_raw_store_val(
            native_memory_t const& memory, ::std::uint64_t input, ::std::uint64_t length, ::std::uint64_t minimum) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            ::std::uint64_t value{};
            if(::uwvm2::runtime::memtag::try_short_adm16_private_raw_store<Operation, native_memory_t, TagStart>(
                   memory, input, length, static_cast<::std::size_t>(minimum), value)) [[likely]]
            { return value; }
            ::std::uint64_t const args_arr[2]{input, length};
            auto const result{::uwvm2::runtime::memtag::execute<true, ::std::uint64_t, false>(
                memory, Operation, ::std::span<::std::uint64_t const>{args_arr, 2u})};
            if(!result) [[unlikely]]
            {
                if(result.operation.error == mt::operation_error::memory_access)
                {
                    constexpr auto maximum{::std::numeric_limits<::std::size_t>::max()};
                    access_failed(memory, input, 0u, length > maximum ? maximum : static_cast<::std::size_t>(length), result.operation.access);
                }
                operation_failed(static_cast<unsigned>(result.error), static_cast<unsigned>(result.operation.error));
            }
            return result.operation.value;
        }

# if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
        template<::uwvm2::extension::memtag::opcode Operation>
        [[nodiscard, gnu::target("bmi2,popcnt"), gnu::noinline]] UWVM_INT_MEMTAG_HELPER_ATTR inline ::std::uint64_t adm16_alloc_one_val_bmi2(
            native_memory_t const& memory, ::std::uint64_t input, ::std::uint64_t minimum) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            ::std::uint64_t value{};
            if(::uwvm2::runtime::memtag::try_leaf_adm16_private_one_granule_bmi2<Operation>(
                   memory, input, static_cast<::std::size_t>(minimum), value)) [[likely]]
            { return value; }
            return adm16_alloc_slow_val<Operation>(memory, input, mt::granule_size, static_cast<::std::size_t>(minimum));
        }

        template<::uwvm2::extension::memtag::opcode Operation>
        [[nodiscard, gnu::target("bmi2,popcnt"), gnu::noinline]] UWVM_INT_MEMTAG_HELPER_ATTR inline ::std::uint64_t adm16_alloc_var_val_bmi2(
            native_memory_t const& memory, ::std::uint64_t input, ::std::uint64_t length, ::std::uint64_t minimum) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            ::std::uint64_t value{};
            if(length == mt::granule_size) [[likely]]
            {
                if(::uwvm2::runtime::memtag::try_leaf_adm16_private_one_granule_bmi2<Operation>(
                       memory, input, static_cast<::std::size_t>(minimum), value)) [[likely]]
                { return value; }
            }
            else if(::uwvm2::runtime::memtag::try_leaf_adm16_private_allocation_bmi2<Operation>(
                        memory, input, length, static_cast<::std::size_t>(minimum), value)) [[likely]]
            { return value; }
            return adm16_alloc_slow_val<Operation>(memory, input, length, static_cast<::std::size_t>(minimum));
        }
# endif

        template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
        [[nodiscard, gnu::noinline]] UWVM_INT_MEMTAG_HELPER_ATTR inline ::std::uint64_t adm16_alloc_one_val(
            native_memory_t const& memory, ::std::uint64_t input, ::std::uint64_t minimum) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            ::std::uint64_t value{};
            if(::uwvm2::runtime::memtag::try_leaf_adm16_private_one_granule<Operation, native_memory_t, TagStart>(
                   memory, input, static_cast<::std::size_t>(minimum), value)) [[likely]]
            { return value; }
            return adm16_alloc_slow_val<Operation, TagStart>(memory, input, mt::granule_size, static_cast<::std::size_t>(minimum));
        }

        template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
        [[nodiscard, gnu::noinline]] UWVM_INT_MEMTAG_HELPER_ATTR inline ::std::uint64_t adm16_alloc_var_val(
            native_memory_t const& memory, ::std::uint64_t input, ::std::uint64_t length, ::std::uint64_t minimum) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            ::std::uint64_t value{};
            if(length == mt::granule_size) [[likely]]
            {
                if(::uwvm2::runtime::memtag::try_leaf_adm16_private_one_granule<Operation, native_memory_t, TagStart>(
                       memory, input, static_cast<::std::size_t>(minimum), value)) [[likely]]
                { return value; }
            }
            else if(::uwvm2::runtime::memtag::try_leaf_adm16_private_allocation<Operation, native_memory_t, TagStart>(
                        memory, input, length, static_cast<::std::size_t>(minimum), value)) [[likely]]
            { return value; }
            return adm16_alloc_slow_val<Operation, TagStart>(memory, input, length, static_cast<::std::size_t>(minimum));
        }

# undef UWVM_INT_MEMTAG_HELPER_ATTR

        template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
        [[gnu::noinline, gnu::cold]] inline void instruction_adm16_alloc_slow(
            native_memory_t const& memory, ::std::byte*& stack, ::std::uint64_t input,
            ::std::uint64_t length, ::std::size_t minimum) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            ::std::uint64_t value{};
            if(length == mt::granule_size)
            {
                if(::uwvm2::runtime::memtag::try_short_adm16_private_one_granule<Operation, native_memory_t, false, TagStart>(
                       memory, input, minimum, value))
                { push<::std::uint64_t>(stack, value); return; }
            }
            else if(::uwvm2::runtime::memtag::try_short_adm16_private_allocation<Operation, native_memory_t, false, TagStart>(
                        memory, input, length, minimum, value))
            { push<::std::uint64_t>(stack, value); return; }
            if(::uwvm2::runtime::memtag::try_medium_adm16_private_allocation<Operation, native_memory_t, TagStart>(
                   memory, input, length, minimum, value))
            { push<::std::uint64_t>(stack, value); return; }
            auto const result{::uwvm2::runtime::memtag::execute_private_allocation<Operation>(memory, input, length)};
            if(!result) [[unlikely]]
            {
                if(result.error == mt::operation_error::memory_access)
                {
                    constexpr auto maximum{::std::numeric_limits<::std::size_t>::max()};
                    access_failed(memory, input, 0u, length > maximum ? maximum : static_cast<::std::size_t>(length), result.access);
                }
                operation_failed(0u, static_cast<unsigned>(result.error));
            }
            push<::std::uint64_t>(stack, result.value);
        }

# if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
        template<::uwvm2::extension::memtag::opcode Operation>
        [[gnu::target("bmi2,popcnt"), gnu::noinline]] inline void instruction_adm16_alloc_bmi2(
            native_memory_t const& memory, ::std::byte*& stack, ::std::uint64_t minimum) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            auto const length{pop<::std::uint64_t>(stack)};
            auto const input{pop<::std::uint64_t>(stack)};
            ::std::uint64_t value{};
            if(length == mt::granule_size) [[likely]]
            {
                if(::uwvm2::runtime::memtag::try_leaf_adm16_private_one_granule_bmi2<Operation>(
                       memory, input, static_cast<::std::size_t>(minimum), value)) [[likely]]
                { push<::std::uint64_t>(stack, value); return; }
            }
            else if(::uwvm2::runtime::memtag::try_leaf_adm16_private_allocation_bmi2<Operation>(
                        memory, input, length, static_cast<::std::size_t>(minimum), value)) [[likely]]
            { push<::std::uint64_t>(stack, value); return; }
            instruction_adm16_alloc_slow<Operation>(memory, stack, input, length, static_cast<::std::size_t>(minimum));
        }
# endif

        template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
        inline void instruction_adm16_alloc(native_memory_t const& memory, ::std::byte*& stack, ::std::uint64_t minimum) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            auto const length{pop<::std::uint64_t>(stack)};
            auto const input{pop<::std::uint64_t>(stack)};
            ::std::uint64_t value{};
            if(length == mt::granule_size) [[likely]]
            {
                if(::uwvm2::runtime::memtag::try_leaf_adm16_private_one_granule<Operation, native_memory_t, TagStart>(
                       memory, input, static_cast<::std::size_t>(minimum), value)) [[likely]]
                { push<::std::uint64_t>(stack, value); return; }
            }
            else if(::uwvm2::runtime::memtag::try_leaf_adm16_private_allocation<Operation, native_memory_t, TagStart>(
                        memory, input, length, static_cast<::std::size_t>(minimum), value)) [[likely]]
            { push<::std::uint64_t>(stack, value); return; }
            instruction_adm16_alloc_slow<Operation, TagStart>(memory, stack, input, length, static_cast<::std::size_t>(minimum));
        }
#endif

        template<::uwvm2::extension::memtag::opcode Operation, ::std::unsigned_integral Address>
        inline void instruction_shared_alloc(native_memory_t const& memory, ::std::byte*& stack, ::std::uint64_t) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            auto const length{pop<Address>(stack)};
            auto const input{pop<Address>(stack)};
#if defined(UWVM_SUPPORT_MMAP)
            if constexpr(sizeof(Address) == 8u && native_memory_t::can_mmap)
            {
                auto const& shadow{memory.memtag_shadow};
                if(shadow.ignored_bits() == 16u && shadow.tag_start_bit() == 60u &&
                   shadow.stable_address() && !shadow.hardware_selected() && shadow.shared_tag_lease_word()) [[likely]]
                {
                    ::std::uint64_t value{};
                    if(length == mt::granule_size) [[likely]]
                    {
                        if(::uwvm2::runtime::memtag::try_leaf_adm16_shared_one_granule<Operation>(memory, input, value)) [[likely]]
                        { push<Address>(stack, value); return; }
                    }
                    else if(::uwvm2::runtime::memtag::try_leaf_adm16_shared_allocation<Operation>(memory, input, length, value)) [[likely]]
                    { push<Address>(stack, value); return; }
                }
            }
#endif
            ::std::array<Address, 2u> values{input, length};
            auto const result{::uwvm2::runtime::memtag::execute<true, Address, true>(
                memory, ::std::integral_constant<mt::opcode, Operation>{}, ::std::span<Address const>{values.data(), 2u})};
            if(!result) [[unlikely]]
            {
                if(result.operation.error == mt::operation_error::memory_access)
                {
                    constexpr auto maximum{::std::numeric_limits<::std::size_t>::max()};
                    auto const bytes{static_cast<::std::uint64_t>(length)};
                    access_failed(memory, input, 0u, bytes > maximum ? maximum : static_cast<::std::size_t>(bytes), result.operation.access);
                }
                operation_failed(static_cast<unsigned>(result.error), static_cast<unsigned>(result.operation.error));
            }
            push<Address>(stack, result.operation.value);
        }

        template<typename Value, ::std::size_t Bytes, bool Signed, bool Store>
        inline void scalar_bytes(::std::byte* buffer, Value& value) noexcept
        {
            if constexpr(::std::is_integral_v<Value>)
            {
                if constexpr(Store) { details::memory64::store_integer<Bytes>(buffer,value); }
                else { value=details::memory64::load_integer<Value,Bytes,Signed>(buffer); }
            }
            else
            {
                static_assert(Bytes==sizeof(Value));
                if constexpr(Store && Bytes==4u) { details::store_f32_le(buffer,value); }
                else if constexpr(Store && Bytes==8u) { details::store_f64_le(buffer,value); }
                else if constexpr(!Store && Bytes==4u) { details::load_f32_le(buffer,value); }
                else if constexpr(!Store && Bytes==8u) { details::load_f64_le(buffer,value); }
                else if constexpr(Store) { ::std::memcpy(buffer,::std::addressof(value),Bytes); }
                else { ::std::memcpy(::std::addressof(value),buffer,Bytes); }
            }
        }

#if defined(UWVM_SUPPORT_MMAP)
        enum class adm_scalar_bounds : unsigned { unavailable, live_length, declared_minimum, full_guard };
        inline constexpr auto wasm64_adm16_mask{
            ::uwvm2::extension::memtag::adm_address_mask(::uwvm2::extension::memtag::address_width::i64,16u)};

        [[nodiscard]] inline bool can_use_adm16_enforcing_scalar(native_memory_t const& memory,
            ::std::uint64_t offset, ::std::size_t bytes) noexcept
        {
            namespace mt = ::uwvm2::extension::memtag;
            auto const& shadow{memory.memtag_shadow};
            return shadow.enabled() && !shadow.shared() && shadow.width()==mt::address_width::i64 &&
                shadow.address_mask()==wasm64_adm16_mask && shadow.tag_start_bit()==60u &&
                shadow.stable_address() && !shadow.hardware_selected() && shadow.tag_data() &&
                memory.memory_begin && memory.memory_length_p &&
                ::uwvm2::extension::adm::masked_access_fits(wasm64_adm16_mask,offset,bytes,UINT64_MAX);
        }

        // The emitter proved a stable private software owner, the fixed tag
        // layout, that the accessing module enforces tag checks, and that the
        // masked base plus the entire memarg cannot wrap.
        // mmap publishes the prepared shadow before publishing the data length.
        template<typename Value, ::std::size_t Bytes, bool Signed, bool Store>
        [[nodiscard]] UWVM_ALWAYS_INLINE inline bool try_adm16_enforcing_scalar(native_memory_t const& memory,
            ::std::uint64_t raw, ::std::uint64_t offset, Value& value) noexcept
        {
            auto const effective{(raw & wasm64_adm16_mask) + offset};
            auto const length{memory.memory_length_p->load(::std::memory_order_acquire)};
            if(effective + Bytes > length) [[unlikely]] { return false; }
            auto const expected{static_cast<::std::uint8_t>(raw >> 60u)};
            auto const* const tags{static_cast<::std::uint8_t const*>(memory.memtag_shadow.tag_data())};
            auto const first{effective >> 4u};
            if constexpr(Bytes == 1u)
            {
                if(tags[first] != expected) [[unlikely]] { return false; }
            }
            else
            {
                auto const last{(effective + Bytes - 1u) >> 4u};
                if(((tags[first] ^ expected) | (tags[last] ^ expected)) != 0u) [[unlikely]] { return false; }
            }
            scalar_bytes<Value,Bytes,Signed,Store>(memory.memory_begin + static_cast<::std::size_t>(effective),value);
            return true;
        }

        [[nodiscard]] inline bool can_use_adm16_hw_scalar(native_memory_t const& memory,
            ::std::uint64_t offset, ::std::size_t bytes) noexcept
        {
# if defined(__linux__) && defined(__aarch64__)
            namespace mt = ::uwvm2::extension::memtag;
            auto const& shadow{memory.memtag_shadow};
            return shadow.enabled() && !shadow.shared() && shadow.width()==mt::address_width::i64 &&
                shadow.address_mask()==wasm64_adm16_mask && shadow.tag_start_bit()==56u &&
                shadow.stable_address() && shadow.hardware_selected() &&
                shadow.hardware_base()==memory.memory_begin &&
                memory.memory_begin && memory.memory_length_p &&
                mt::hardware_mte::canonical_native_span(reinterpret_cast<::std::uintptr_t>(memory.memory_begin),
                    memory.get_acquire_reserved_space_ceil()) &&
                ::uwvm2::extension::adm::masked_access_fits(wasm64_adm16_mask,offset,bytes,UINT64_MAX);
# else
            static_cast<void>(memory); static_cast<void>(offset); static_cast<void>(bytes);
            return false;
# endif
        }

        template<typename Value, ::std::size_t Bytes, bool Signed, bool Store>
        [[nodiscard]] UWVM_ALWAYS_INLINE inline bool try_adm16_hw_scalar(native_memory_t const& memory,
            ::std::uint64_t raw, ::std::uint64_t offset, Value& value) noexcept
        {
# if defined(__linux__) && defined(__aarch64__)
            if(::uwvm2::runtime::memtag::deferred::controlled_fault_delivery()) [[unlikely]] { return false; }
            auto const effective{(raw & wasm64_adm16_mask) + offset};
            if constexpr(Store && Bytes > 1u)
            {
                if(((effective & 15u) + Bytes) > 16u) [[unlikely]] { return false; }
            }
            auto const length{memory.memory_length_p->load(::std::memory_order_acquire)};
            if(effective + Bytes > length) [[unlikely]] { return false; }
            auto* const ptr{memory.memory_begin + static_cast<::std::size_t>(effective)};
            auto* const tagged_ptr{reinterpret_cast<::std::byte*>(
                reinterpret_cast<::std::uintptr_t>(ptr) | (raw & (UINT64_C(15) << 56u)))};
            scalar_bytes<Value,Bytes,Signed,Store>(tagged_ptr,value);
            return true;
# else
            static_cast<void>(memory); static_cast<void>(raw); static_cast<void>(offset); static_cast<void>(value);
            return false;
# endif
        }

        // Emitted for a private, stable mapping after proving mask+offset+Bytes
        // representable. A varying sub-OS-page tail always needs its byte length
        // unless the complete reachable access is below the declared minimum.
        template<typename Value, ::std::size_t Bytes, bool Signed, bool Store, bool Wasm64Adm16=false>
        UWVM_ALWAYS_INLINE inline void adm_scalar_access(adm_scalar_bounds bounds, native_memory_t const& memory,
            ::std::uint64_t raw, ::std::uint64_t offset, Value& value) noexcept
        {
            auto const mask{Wasm64Adm16 ? wasm64_adm16_mask : memory.memtag_shadow.address_mask()};
            auto const effective{(raw & mask)+offset};
            if(bounds == adm_scalar_bounds::live_length)
            {
                auto const length{memory.memory_length_p->load(::std::memory_order_acquire)};
                if(effective+Bytes > length) [[unlikely]]
                { details::memory_oob_terminate(memory,offset,{.offset=effective,.offset_65_bit=false},length,Bytes); }
            }
            // The translated range fits either the live data or the qualified,
            // immutable mmap reservation, including the final accessed byte.
            auto* begin{memory.memory_begin+static_cast<::std::size_t>(effective)};
#if UWVM2_HAS_INT_ADM_GUARD && defined(UWVM_RUNTIME_LLVM_JIT)
            if(bounds == adm_scalar_bounds::full_guard)
            {
                namespace guard=::uwvm2::runtime::compiler::shared::int_adm_guard;
                ::std::uint64_t bits{};
                auto* encoded{reinterpret_cast<::std::byte*>(::std::addressof(bits))};
                if constexpr(Store)
                {
                    if constexpr(Bytes>1u)
                    {
                        auto const page{::std::uint64_t{1} << memory.custom_page_size_log2};
                        if((effective&(page-1u)) > page-Bytes)
                        { static_cast<void>(guard::load<1u>(begin+Bytes-1u)); }
                    }
                    scalar_bytes<Value,Bytes,Signed,true>(encoded,value);
                    guard::store<Bytes>(begin,bits);
                }
                else
                {
                    bits=guard::load<Bytes>(begin);
                    scalar_bytes<Value,Bytes,Signed,false>(encoded,value);
                }
                return;
            }
#endif
            scalar_bytes<Value,Bytes,Signed,Store>(begin,value);
        }

        template<adm_scalar_bounds Bounds, ::std::unsigned_integral Address, typename Value, ::std::size_t Bytes, bool Signed, bool Store>
        inline void adm_scalar(native_memory_t const& memory,::std::byte*& stack,::std::uint64_t offset) noexcept
        {
            Value value{};
            if constexpr(Store)
            {
                // Moving a floating payload through an x87 return value may quiet a signalling NaN.
                stack -= sizeof(Value);
                ::std::memcpy(::std::addressof(value),stack,sizeof(Value));
            }
            auto const raw{pop<Address>(stack)};
            adm_scalar_access<Value,Bytes,Signed,Store>(Bounds,memory,raw,offset,value);
            if constexpr(!Store) { push(stack,value); }
        }
#endif

        // Separate tagged scalar handlers preserve the ordinary memory opfuncs.
        // No tag-mode branch is inserted into disabled/uninstrumented execution.
        template<::std::unsigned_integral Address, bool Shared, typename Value, ::std::size_t Bytes, bool Signed, bool Store>
        inline void scalar(native_memory_t const& memory,::std::byte*& stack,::std::uint64_t offset) noexcept
        {
            static_assert(Bytes>=1u && Bytes<=sizeof(Value) && sizeof(Value)<=16u);
            Value value{};
            if constexpr(Store)
            {
                // Copy floating representations directly; an x87 return ABI can
                // otherwise quiet signalling NaNs while merely transporting bits.
                stack-=sizeof(Value);::std::memcpy(::std::addressof(value),stack,sizeof(Value));
            }
            auto const pointer{pop<Address>(stack)};
            auto const result{::uwvm2::runtime::memtag::with_guest_op_access<Store,Address,Shared>(
                memory,pointer,offset,Bytes,[&](::std::span<::std::byte> data) noexcept
                {
                    ::std::array<::std::byte,Bytes> temporary{};
                    auto* buffer{data.data()};
                    if constexpr(Shared)
                    {
                        buffer=temporary.data();
                        if constexpr(!Store)
                        {
                            for(::std::size_t index{};index!=Bytes;++index)
                            { buffer[index]=::std::atomic_ref<::std::byte>(data[index]).load(::std::memory_order_relaxed); }
                        }
                    }
                    scalar_bytes<Value,Bytes,Signed,Store>(buffer,value);
                    if constexpr(Shared && Store)
                    {
                        for(::std::size_t index{};index!=Bytes;++index)
                        { ::std::atomic_ref<::std::byte>(data[index]).store(buffer[index],::std::memory_order_relaxed); }
                    }
                })};
            if(!result) { access_failed(memory,pointer,offset,Bytes,result); }
            if constexpr(!Store) { push(stack,value); }
        }

        // The i686 translator binds this materialized-stack action to a private
        // integer access under the immutable software synchronous/crash policy.
        template<::std::unsigned_integral Address, typename Value, ::std::size_t Bytes, bool Signed, bool Store, bool Adm16=false>
        inline void scalar_enforcing(native_memory_t const& memory,::std::byte*& stack,::std::uint64_t offset) noexcept
        {
            static_assert(::std::same_as<Value,details::wasm_i32> || ::std::same_as<Value,details::wasm_i64>);
            static_assert(Bytes>=1u && Bytes<=sizeof(Value));
            Value value{};
            if constexpr(Store) { value=pop<Value>(stack); }
            auto const pointer{pop<Address>(stack)};
            auto const accessed{[&]() noexcept
            {
#if defined(UWVM_SUPPORT_MMAP)
                if constexpr(Adm16)
                {
                    static_assert(::std::same_as<Address,::std::uint64_t>);
                    return try_adm16_enforcing_scalar<Value,Bytes,Signed,Store>(memory,pointer,offset,value);
                }
#endif
                return false;
            }()};
            if(!accessed) [[unlikely]]
            {
                auto const result{::uwvm2::runtime::memtag::with_access_policy<Address,false,false,true>(
                    memory,pointer,offset,Bytes,[&](::std::span<::std::byte> data) noexcept
                    { scalar_bytes<Value,Bytes,Signed,Store>(data.data(),value); })};
                if(!result) { access_failed(memory,pointer,offset,Bytes,result); }
            }
            if constexpr(!Store) { push(stack,value); }
        }

        template<scalar_policy Policy, ::std::unsigned_integral Address, typename Value, ::std::size_t Bytes, bool Signed, bool Store>
        UWVM_ALWAYS_INLINE inline constexpr void checked_integer_access(native_memory_t const& memory, Address raw,
            ::std::uint64_t offset, Value& value, ::std::byte const*& ip) noexcept
        {
            static_assert(Policy != scalar_policy::adm && Policy != scalar_policy::adm16_live &&
                          Policy != scalar_policy::adm16_live_local && Policy != scalar_policy::adm16_live_local_disp &&
                          Policy != scalar_policy::adm16_live_local2 && Policy != scalar_policy::adm16_live_local2_disp &&
                          Policy != scalar_policy::adm16_const_verified_load);
            ::std::byte const* encoded_origin{};
            if constexpr(Policy==scalar_policy::synchronous_log || Policy==scalar_policy::software_async)
            {
                // [module][function][Wasm offset][successor] in the translated instruction.
                encoded_origin=ip;
                ip+=3u*sizeof(::std::uint64_t);
            }
            auto access{[&](::std::span<::std::byte> data) noexcept
            {
                scalar_bytes<Value,Bytes,Signed,Store>(data.data(),value);
            }};
            auto const result{[&]() noexcept
            {
                if constexpr(Policy==scalar_policy::enforcing || Policy==scalar_policy::adm16_enforcing ||
                             Policy==scalar_policy::adm16_enforcing_local || Policy==scalar_policy::adm16_enforcing_local_disp ||
                             Policy==scalar_policy::adm16_enforcing_local2 || Policy==scalar_policy::adm16_enforcing_local2_disp)
                {
                    ::uwvm2::extension::memtag::scoped_access_checks checks{true};
                    return ::uwvm2::runtime::memtag::with_access_policy<Address,false,false,true>(
                        memory,raw,offset,Bytes,access);
                }
                else if constexpr(Policy==scalar_policy::synchronous_log)
                { return ::uwvm2::runtime::memtag::with_access_policy<Address,false,false,false,true>(
                    memory,raw,offset,Bytes,access,encoded_origin); }
                else if constexpr(Policy==scalar_policy::software_async)
                { return ::uwvm2::runtime::memtag::with_access_policy<Address,false,true,false,true>(
                    memory,raw,offset,Bytes,access,encoded_origin); }
                else { return ::uwvm2::runtime::memtag::with_guest_op_access<Store,Address,false>(
                    memory,raw,offset,Bytes,access); }
            }()};
            // The checked-access bridge has released every pin before reporting.
            if(!result) { access_failed(memory,raw,offset,Bytes,result); }
        }

        // Both ADM and checked MTE access use the typed operand layout selected by the translator.
        template<::std::unsigned_integral Address, typename Value, ::std::size_t Bytes, bool Signed, bool Store,
                 memtag_details::scalar_policy Policy, uwvm_interpreter_translate_option_t Option, ::std::size_t ValuePos, ::std::size_t AddressPos,
                 uwvm_int_stack_top_type... Type>
        UWVM_ALWAYS_INLINE inline constexpr void execute_scalar_cached(Type&... args) UWVM_THROWS
        {
            using wasm_address = ::std::conditional_t<sizeof(Address)==4u,details::wasm_i32,details::wasm_i64>;
            constexpr bool integer{::std::same_as<Value,details::wasm_i32> || ::std::same_as<Value,details::wasm_i64>};
            constexpr bool is_adm16_live{Policy==scalar_policy::adm16_live || Policy==scalar_policy::adm16_live_local ||
                                         Policy==scalar_policy::adm16_live_local_disp ||
                                         Policy==scalar_policy::adm16_live_local2 || Policy==scalar_policy::adm16_live_local2_disp};
            constexpr bool is_adm16_enforcing{Policy==scalar_policy::adm16_enforcing || Policy==scalar_policy::adm16_enforcing_local ||
                                              Policy==scalar_policy::adm16_enforcing_local_disp ||
                                              Policy==scalar_policy::adm16_enforcing_local2 || Policy==scalar_policy::adm16_enforcing_local2_disp};
            constexpr bool is_adm16_hw{Policy==scalar_policy::adm16_hw || Policy==scalar_policy::adm16_hw_local ||
                                       Policy==scalar_policy::adm16_hw_local_disp ||
                                       Policy==scalar_policy::adm16_hw_local2 || Policy==scalar_policy::adm16_hw_local2_disp};
            constexpr bool is_local_load{Policy==scalar_policy::adm16_live_local || Policy==scalar_policy::adm16_enforcing_local ||
                                         Policy==scalar_policy::adm16_hw_local ||
                                         Policy==scalar_policy::adm16_live_local_disp || Policy==scalar_policy::adm16_enforcing_local_disp ||
                                         Policy==scalar_policy::adm16_hw_local_disp};
            constexpr bool is_local2_store{Policy==scalar_policy::adm16_live_local2 || Policy==scalar_policy::adm16_enforcing_local2 ||
                                           Policy==scalar_policy::adm16_hw_local2 ||
                                           Policy==scalar_policy::adm16_live_local2_disp || Policy==scalar_policy::adm16_enforcing_local2_disp ||
                                           Policy==scalar_policy::adm16_hw_local2_disp};
            constexpr bool has_addr_disp{Policy==scalar_policy::adm16_live_local_disp || Policy==scalar_policy::adm16_enforcing_local_disp ||
                                         Policy==scalar_policy::adm16_hw_local_disp ||
                                         Policy==scalar_policy::adm16_live_local2_disp || Policy==scalar_policy::adm16_enforcing_local2_disp ||
                                         Policy==scalar_policy::adm16_hw_local2_disp};
            constexpr bool is_const_verified{Policy==scalar_policy::adm16_const_verified_load};
            constexpr bool is_adm16_software_async{Policy==scalar_policy::adm16_software_async};
            constexpr bool unchecked_adm{Policy==scalar_policy::adm || is_adm16_live || is_const_verified};
            static_assert(integer || ((unchecked_adm || is_adm16_enforcing || is_adm16_hw || is_adm16_software_async) && ::std::is_floating_point_v<Value> &&
                                      !Signed && Bytes==sizeof(Value)));
            static_assert(Bytes>=1u && Bytes<=sizeof(Value));
            constexpr auto value_begin{details::stacktop_range_begin_pos<Option,Value>()};
            constexpr auto value_end{details::stacktop_range_end_pos<Option,Value>()};
            constexpr auto address_begin{details::stacktop_range_begin_pos<Option,wasm_address>()};
            constexpr auto address_end{details::stacktop_range_end_pos<Option,wasm_address>()};

            // [handler][owner][u64 offset][policy-specific immediates][successor]
            // All slots belong to this translated instruction or its successor.
            if constexpr(Option.is_tail_call) { args...[0]+=sizeof(uwvm_interpreter_opfunc_t<Type...>); }
            else { args...[0]+=sizeof(uwvm_interpreter_opfunc_byref_t<Type...>); }
            if constexpr(is_const_verified)
            {
                static_assert(!Store);
                auto const host_ptr{details::read_imm<::std::byte*>(args...[0])};
                Value loaded{};
                scalar_bytes<Value,Bytes,Signed,false>(host_ptr,loaded);
                if constexpr(value_begin!=value_end)
                {
                    constexpr auto position{details::ring_prev_pos(ValuePos,value_begin,value_end)};
                    details::set_curr_val_to_stacktop_cache<Option,Value,position>(loaded,args...);
                }
                else
                {
                    ::std::memcpy(args...[1],::std::addressof(loaded),sizeof(loaded));
                    args...[1]+=sizeof(loaded);
                }
            }
            else
            {
            auto const memory{details::read_imm<native_memory_t*>(args...[0])};
            auto const offset{details::read_imm<::std::uint64_t>(args...[0])};
            Value value{};
            wasm_address address{};
            if constexpr(is_local2_store)
            {
                static_assert(Store && ::std::same_as<Address,::std::uint64_t>);
                auto const addr_local_offset{details::read_imm<::std::size_t>(args...[0])};
                [[maybe_unused]] ::std::uint64_t addr_disp{};
                if constexpr(has_addr_disp) { addr_disp = details::read_imm<::std::uint64_t>(args...[0]); }
                auto const val_local_offset{details::read_imm<::std::size_t>(args...[0])};
                ::std::memcpy(::std::addressof(address),args...[2]+addr_local_offset,sizeof(address));
                if constexpr(has_addr_disp) { address = static_cast<wasm_address>(static_cast<::std::uint64_t>(address) + addr_disp); }
                ::std::memcpy(::std::addressof(value),args...[2]+val_local_offset,sizeof(value));
            }
            else
            {
                if constexpr(Store && !integer && value_begin==value_end)
                {
                    // Preserve a spilled floating payload, including a signalling NaN.
                    args...[1]-=sizeof(Value);
                    ::std::memcpy(::std::addressof(value),args...[1],sizeof(Value));
                }
                else if constexpr(Store)
                { value=get_curr_val_from_operand_stack_top<Option,Value,ValuePos>(args...); }
                if constexpr(is_local_load)
                {
                    static_assert(!Store && ::std::same_as<Address,::std::uint64_t>);
                    auto const local_offset{details::read_imm<::std::size_t>(args...[0])};
                    [[maybe_unused]] ::std::uint64_t addr_disp{};
                    if constexpr(has_addr_disp) { addr_disp = details::read_imm<::std::uint64_t>(args...[0]); }
                    ::std::memcpy(::std::addressof(address),args...[2]+local_offset,sizeof(address));
                    if constexpr(has_addr_disp) { address = static_cast<wasm_address>(static_cast<::std::uint64_t>(address) + addr_disp); }
                }
                else if constexpr(Store && (value_begin!=value_end && value_begin==address_begin && value_end==address_end))
                {
                    static_assert(ValuePos==AddressPos);
                    if constexpr(address_end-address_begin>=2uz)
                    {
                        constexpr auto position{details::ring_next_pos(AddressPos,address_begin,address_end)};
                        address=get_curr_val_from_operand_stack_top<Option,wasm_address,position>(args...);
                    }
                    else
                    {
                        // A one-slot merged ring contains only the store value;
                        // its address was spilled by the normal typed emitter.
                        address=get_curr_val_from_operand_stack_cache<wasm_address>(args...);
                    }
                }
                else { address=get_curr_val_from_operand_stack_top<Option,wasm_address,AddressPos>(args...); }
            }
            auto const raw{static_cast<Address>(address)};
#if defined(UWVM_SUPPORT_MMAP)
            if constexpr(is_adm16_live)
            {
                static_assert(::std::same_as<Address,::std::uint64_t>);
                adm_scalar_access<Value,Bytes,Signed,Store,true>(adm_scalar_bounds::live_length,*memory,raw,offset,value);
            }
            else if constexpr(Policy==scalar_policy::adm)
            {
                // Other ADM geometries share one handler per pair of register positions.
                auto const bounds{details::read_imm<adm_scalar_bounds>(args...[0])};
                adm_scalar_access<Value,Bytes,Signed,Store>(bounds,*memory,raw,offset,value);
            }
            else if constexpr(is_adm16_hw)
            {
                static_assert(::std::same_as<Address,::std::uint64_t>);
                if(!try_adm16_hw_scalar<Value,Bytes,Signed,Store>(*memory,raw,offset,value)) [[unlikely]]
                {
                    checked_integer_access<Policy,Address,Value,Bytes,Signed,Store>(*memory,raw,offset,value,args...[0]);
                }
            }
            else if constexpr(is_adm16_enforcing)
            {
                static_assert(::std::same_as<Address,::std::uint64_t>);
                if(!try_adm16_enforcing_scalar<Value,Bytes,Signed,Store>(*memory,raw,offset,value)) [[unlikely]]
                {
                    // Reuse the complete ordinary failure path to retain the
                    // bounds priority and the exact first mismatching granule.
                    checked_integer_access<Policy,Address,Value,Bytes,Signed,Store>(*memory,raw,offset,value,args...[0]);
                }
            }
            else if constexpr(is_adm16_software_async)
            {
                static_assert(::std::same_as<Address,::std::uint64_t>);
                if(try_adm16_enforcing_scalar<Value,Bytes,Signed,Store>(*memory,raw,offset,value)) [[likely]]
                {
                    args...[0] += 3u * sizeof(::std::uint64_t);
                }
                else
                {
                    checked_integer_access<scalar_policy::software_async,Address,Value,Bytes,Signed,Store>(*memory,raw,offset,value,args...[0]);
                }
            }
            else
#endif
            {
                checked_integer_access<Policy,Address,Value,Bytes,Signed,Store>(*memory,raw,offset,value,args...[0]);
            }
            if constexpr(!Store)
            {
                if constexpr(value_begin!=value_end)
                {
                    if constexpr((value_begin==address_begin && value_end==address_end) && !is_local_load)
                    {
                        static_assert(ValuePos==AddressPos);
                        details::set_curr_val_to_stacktop_cache<Option,Value,ValuePos>(value,args...);
                    }
                    else
                    {
                        constexpr auto position{details::ring_prev_pos(ValuePos,value_begin,value_end)};
                        details::set_curr_val_to_stacktop_cache<Option,Value,position>(value,args...);
                    }
                }
                else
                {
                    // [older operands][reserved result] frame end.
                    ::std::memcpy(args...[1],::std::addressof(value),sizeof(value));
                    args...[1]+=sizeof(value);
                }
            }
            }
        }

        // Stack-top-cached direct ADM16 memtag operations (zero stack-top flush, zero indirect call).
        template<::uwvm2::extension::memtag::opcode Operation, uwvm_interpreter_translate_option_t Option,
                 ::std::size_t Pos, unsigned TagStart, uwvm_int_stack_top_type... Type>
        UWVM_ALWAYS_INLINE inline constexpr void execute_adm16_unary_cached(Type&... args) UWVM_THROWS
        {
            namespace mt = ::uwvm2::extension::memtag;
            using wasm_i64 = details::wasm_i64;
            constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64, 16u, TagStart)};
            constexpr auto i64_begin{details::stacktop_range_begin_pos<Option, wasm_i64>()};
            constexpr auto i64_end{details::stacktop_range_end_pos<Option, wasm_i64>()};

            if constexpr(Option.is_tail_call) { args...[0] += sizeof(uwvm_interpreter_opfunc_t<Type...>); }
            else { args...[0] += sizeof(uwvm_interpreter_opfunc_byref_t<Type...>); }

            [[maybe_unused]] native_memory_t* memory{};
            [[maybe_unused]] ::std::uint64_t minimum{};
            if constexpr(Operation == mt::opcode::load)
            {
                memory = details::read_imm<native_memory_t*>(args...[0]);
                minimum = details::read_imm<::std::uint64_t>(args...[0]);
            }
            else if constexpr(Operation == mt::opcode::random)
            {
                memory = details::read_imm<native_memory_t*>(args...[0]);
            }

            ::std::uint64_t raw{};
            if constexpr(i64_begin != i64_end)
            { raw = static_cast<::std::uint64_t>(get_curr_val_from_operand_stack_top<Option, wasm_i64, Pos>(args...)); }
            else
            { raw = static_cast<::std::uint64_t>(get_curr_val_from_operand_stack_cache<wasm_i64>(args...)); }

            ::std::uint64_t out{};
            if constexpr(Operation == mt::opcode::extract)
            { out = (raw >> TagStart) & 15u; }
            else if constexpr(Operation == mt::opcode::untag)
            { out = raw & ~geometry.pointer_tag_mask; }
#if defined(UWVM_SUPPORT_MMAP)
            else if constexpr(Operation == mt::opcode::load)
            {
                auto const address{raw & geometry.address_mask};
                if(address < minimum) [[likely]]
                {
                    auto const* const tags{static_cast<::std::uint8_t const*>(memory->memtag_shadow.tag_data())};
                    auto const tag{static_cast<::std::uint64_t>(tags[static_cast<::std::size_t>(address >> 4u)] & 15u)};
                    out = (raw & ~geometry.pointer_tag_mask) | (tag << TagStart);
                }
                else
                {
                    auto const length{memory->memory_length_p->load(::std::memory_order_acquire)};
                    if(address < length && length <= memory->memtag_shadow.prepared_memory_bytes()) [[likely]]
                    {
                        auto const* const tags{static_cast<::std::uint8_t const*>(memory->memtag_shadow.tag_data())};
                        auto const tag{static_cast<::std::uint64_t>(tags[static_cast<::std::size_t>(address >> 4u)] & 15u)};
                        out = (raw & ~geometry.pointer_tag_mask) | (tag << TagStart);
                    }
                    else { out = adm16_load_slow_val(*memory, raw); }
                }
            }
            else if constexpr(Operation == mt::opcode::random)
            { out = adm16_random_val<TagStart>(*memory, raw); }
#endif
            if constexpr(i64_begin != i64_end)
            { details::set_curr_val_to_stacktop_cache<Option, wasm_i64, Pos>(static_cast<wasm_i64>(out), args...); }
            else
            {
                auto const signed_out{static_cast<wasm_i64>(out)};
                ::std::memcpy(args...[1], ::std::addressof(signed_out), sizeof(signed_out));
                args...[1] += sizeof(signed_out);
            }
        }

        template<::uwvm2::extension::memtag::opcode Operation, bool UseBmi2, uwvm_interpreter_translate_option_t Option,
                 ::std::size_t Pos, unsigned TagStart, uwvm_int_stack_top_type... Type>
        UWVM_ALWAYS_INLINE inline constexpr void execute_adm16_binary_cached(Type&... args) UWVM_THROWS
        {
            namespace mt = ::uwvm2::extension::memtag;
            using wasm_i64 = details::wasm_i64;
            constexpr auto geometry{mt::make_tag_geometry(mt::address_width::i64, 16u, TagStart)};
            constexpr bool is_pure{Operation == mt::opcode::insert || Operation == mt::opcode::copy || Operation == mt::opcode::sub};
            constexpr bool is_void{Operation == mt::opcode::store || Operation == mt::opcode::storez};
            constexpr bool is_raw_store{Operation == mt::opcode::store || Operation == mt::opcode::storez ||
                                        Operation == mt::opcode::untagstore || Operation == mt::opcode::untagstorez};
            constexpr auto i64_begin{details::stacktop_range_begin_pos<Option, wasm_i64>()};
            constexpr auto i64_end{details::stacktop_range_end_pos<Option, wasm_i64>()};

            if constexpr(Option.is_tail_call) { args...[0] += sizeof(uwvm_interpreter_opfunc_t<Type...>); }
            else { args...[0] += sizeof(uwvm_interpreter_opfunc_byref_t<Type...>); }

            [[maybe_unused]] native_memory_t* memory{};
            [[maybe_unused]] ::std::uint64_t minimum{};
            if constexpr(!is_pure)
            {
                memory = details::read_imm<native_memory_t*>(args...[0]);
                minimum = details::read_imm<::std::uint64_t>(args...[0]);
            }

            ::std::uint64_t rhs{};
            ::std::uint64_t lhs{};
            if constexpr(i64_begin != i64_end)
            {
                constexpr ::std::size_t ring_sz{i64_end - i64_begin};
                constexpr ::std::size_t next_pos{details::ring_next_pos(Pos, i64_begin, i64_end)};
                rhs = static_cast<::std::uint64_t>(get_curr_val_from_operand_stack_top<Option, wasm_i64, Pos>(args...));
                if constexpr(ring_sz >= 2uz)
                { lhs = static_cast<::std::uint64_t>(get_curr_val_from_operand_stack_top<Option, wasm_i64, next_pos>(args...)); }
                else if constexpr(is_void)
                { lhs = static_cast<::std::uint64_t>(get_curr_val_from_operand_stack_cache<wasm_i64>(args...)); }
                else
                { lhs = static_cast<::std::uint64_t>(peek_curr_val_from_operand_stack_cache<wasm_i64>(args...)); }
            }
            else
            {
                rhs = static_cast<::std::uint64_t>(get_curr_val_from_operand_stack_cache<wasm_i64>(args...));
                lhs = static_cast<::std::uint64_t>(get_curr_val_from_operand_stack_cache<wasm_i64>(args...));
            }

            ::std::uint64_t out{};
            if constexpr(Operation == mt::opcode::insert)
            { out = (lhs & ~geometry.pointer_tag_mask) | ((rhs & 15u) << TagStart); }
            else if constexpr(Operation == mt::opcode::copy)
            { out = (lhs & ~geometry.pointer_tag_mask) | (rhs & geometry.pointer_tag_mask); }
            else if constexpr(Operation == mt::opcode::sub)
            { out = (lhs & geometry.address_mask) - (rhs & geometry.address_mask); }
#if defined(UWVM_SUPPORT_MMAP)
            else if constexpr(is_raw_store)
            { out = adm16_raw_store_val<Operation, TagStart>(*memory, lhs, rhs, minimum); }
            else if constexpr(Operation == mt::opcode::activate || Operation == mt::opcode::release)
            {
                if(rhs == mt::granule_size) [[likely]]
                {
                    if(!::uwvm2::runtime::memtag::try_leaf_adm16_private_one_granule<Operation, native_memory_t, TagStart>(
                           *memory, lhs, static_cast<::std::size_t>(minimum), out)) [[unlikely]]
                    { out = adm16_alloc_slow_val<Operation, TagStart>(*memory, lhs, mt::granule_size, static_cast<::std::size_t>(minimum)); }
                }
                else
                {
                    if(!::uwvm2::runtime::memtag::try_leaf_adm16_private_allocation<Operation, native_memory_t, TagStart>(
                           *memory, lhs, rhs, static_cast<::std::size_t>(minimum), out)) [[unlikely]]
                    { out = adm16_alloc_slow_val<Operation, TagStart>(*memory, lhs, rhs, static_cast<::std::size_t>(minimum)); }
                }
            }
            else
            {
# if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
                if constexpr(TagStart == 60u && UseBmi2 && Operation != mt::opcode::activate && Operation != mt::opcode::release)
                { out = adm16_alloc_var_val_bmi2<Operation>(*memory, lhs, rhs, minimum); }
                else
# endif
                { out = adm16_alloc_var_val<Operation, TagStart>(*memory, lhs, rhs, minimum); }
            }
#endif
            if constexpr(!is_void)
            {
                if constexpr(i64_begin != i64_end)
                {
                    constexpr ::std::size_t ring_sz{i64_end - i64_begin};
                    constexpr ::std::size_t next_pos{details::ring_next_pos(Pos, i64_begin, i64_end)};
                    if constexpr(ring_sz >= 2uz)
                    { details::set_curr_val_to_stacktop_cache<Option, wasm_i64, next_pos>(static_cast<wasm_i64>(out), args...); }
                    else
                    { set_curr_val_to_operand_stack_cache_top(static_cast<wasm_i64>(out), args...); }
                }
                else
                {
                    auto const signed_out{static_cast<wasm_i64>(out)};
                    ::std::memcpy(args...[1], ::std::addressof(signed_out), sizeof(signed_out));
                    args...[1] += sizeof(signed_out);
                }
            }
        }

#if defined(UWVM_SUPPORT_MMAP)
        template<::uwvm2::extension::memtag::opcode Operation, bool OneGranule, bool UseBmi2,
                 uwvm_interpreter_translate_option_t Option, ::std::size_t Pos, unsigned TagStart, uwvm_int_stack_top_type... Type>
        UWVM_ALWAYS_INLINE inline constexpr void execute_adm16_alloc_imm_cached(Type&... args) UWVM_THROWS
        {
            namespace mt = ::uwvm2::extension::memtag;
            using wasm_i64 = details::wasm_i64;
            constexpr auto i64_begin{details::stacktop_range_begin_pos<Option, wasm_i64>()};
            constexpr auto i64_end{details::stacktop_range_end_pos<Option, wasm_i64>()};

            if constexpr(Option.is_tail_call) { args...[0] += sizeof(uwvm_interpreter_opfunc_t<Type...>); }
            else { args...[0] += sizeof(uwvm_interpreter_opfunc_byref_t<Type...>); }

            auto const memory{details::read_imm<native_memory_t*>(args...[0])};
            auto const minimum{details::read_imm<::std::uint64_t>(args...[0])};
            [[maybe_unused]] ::std::uint64_t length{};
            if constexpr(!OneGranule) { length = details::read_imm<::std::uint64_t>(args...[0]); }

            ::std::uint64_t input{};
            if constexpr(i64_begin != i64_end)
            { input = static_cast<::std::uint64_t>(get_curr_val_from_operand_stack_top<Option, wasm_i64, Pos>(args...)); }
            else
            { input = static_cast<::std::uint64_t>(get_curr_val_from_operand_stack_cache<wasm_i64>(args...)); }

            ::std::uint64_t out{};
            if constexpr(Operation == mt::opcode::activate || Operation == mt::opcode::release)
            {
                if constexpr(OneGranule)
                {
                    if(!::uwvm2::runtime::memtag::try_leaf_adm16_private_one_granule<Operation, native_memory_t, TagStart>(
                           *memory, input, static_cast<::std::size_t>(minimum), out)) [[unlikely]]
                    { out = adm16_alloc_slow_val<Operation, TagStart>(*memory, input, mt::granule_size, static_cast<::std::size_t>(minimum)); }
                }
                else
                {
                    if(length == mt::granule_size) [[likely]]
                    {
                        if(!::uwvm2::runtime::memtag::try_leaf_adm16_private_one_granule<Operation, native_memory_t, TagStart>(
                               *memory, input, static_cast<::std::size_t>(minimum), out)) [[unlikely]]
                        { out = adm16_alloc_slow_val<Operation, TagStart>(*memory, input, mt::granule_size, static_cast<::std::size_t>(minimum)); }
                    }
                    else
                    {
                        if(!::uwvm2::runtime::memtag::try_leaf_adm16_private_allocation<Operation, native_memory_t, TagStart>(
                               *memory, input, length, static_cast<::std::size_t>(minimum), out)) [[unlikely]]
                        { out = adm16_alloc_slow_val<Operation, TagStart>(*memory, input, length, static_cast<::std::size_t>(minimum)); }
                    }
                }
            }
            else if constexpr(OneGranule)
            {
# if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
                if constexpr(TagStart == 60u && UseBmi2 && Operation != mt::opcode::activate && Operation != mt::opcode::release)
                { out = adm16_alloc_one_val_bmi2<Operation>(*memory, input, minimum); }
                else
# endif
                { out = adm16_alloc_one_val<Operation, TagStart>(*memory, input, minimum); }
            }
            else
            {
# if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
                if constexpr(TagStart == 60u && UseBmi2 && Operation != mt::opcode::activate && Operation != mt::opcode::release)
                { out = adm16_alloc_var_val_bmi2<Operation>(*memory, input, length, minimum); }
                else
# endif
                { out = adm16_alloc_var_val<Operation, TagStart>(*memory, input, length, minimum); }
            }

            if constexpr(i64_begin != i64_end)
            { details::set_curr_val_to_stacktop_cache<Option, wasm_i64, Pos>(static_cast<wasm_i64>(out), args...); }
            else
            {
                auto const signed_out{static_cast<wasm_i64>(out)};
                ::std::memcpy(args...[1], ::std::addressof(signed_out), sizeof(signed_out));
                args...[1] += sizeof(signed_out);
            }
        }
# endif
    }

    template<::uwvm2::extension::memtag::opcode Operation, uwvm_interpreter_translate_option_t Option,
             ::std::size_t Pos, unsigned TagStart, uwvm_int_stack_top_type... Type>
        requires(Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_adm16_unary_cached(Type... args) UWVM_THROWS
    {
        memtag_details::execute_adm16_unary_cached<Operation, Option, Pos, TagStart>(args...);
        uwvm_interpreter_opfunc_t<Type...> next{};
        ::std::memcpy(::std::addressof(next), args...[0], sizeof(next));
        UWVM_MUSTTAIL return next(args...);
    }
    template<::uwvm2::extension::memtag::opcode Operation, uwvm_interpreter_translate_option_t Option,
             ::std::size_t Pos, unsigned TagStart, uwvm_int_stack_top_type... Type>
        requires(!Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_adm16_unary_cached(Type&... args) UWVM_THROWS
    { memtag_details::execute_adm16_unary_cached<Operation, Option, Pos, TagStart>(args...); }

    template<::uwvm2::extension::memtag::opcode Operation, bool UseBmi2, uwvm_interpreter_translate_option_t Option,
             ::std::size_t Pos, unsigned TagStart, uwvm_int_stack_top_type... Type>
        requires(Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_adm16_binary_cached(Type... args) UWVM_THROWS
    {
        memtag_details::execute_adm16_binary_cached<Operation, UseBmi2, Option, Pos, TagStart>(args...);
        uwvm_interpreter_opfunc_t<Type...> next{};
        ::std::memcpy(::std::addressof(next), args...[0], sizeof(next));
        UWVM_MUSTTAIL return next(args...);
    }
    template<::uwvm2::extension::memtag::opcode Operation, bool UseBmi2, uwvm_interpreter_translate_option_t Option,
             ::std::size_t Pos, unsigned TagStart, uwvm_int_stack_top_type... Type>
        requires(!Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_adm16_binary_cached(Type&... args) UWVM_THROWS
    { memtag_details::execute_adm16_binary_cached<Operation, UseBmi2, Option, Pos, TagStart>(args...); }

#if defined(UWVM_SUPPORT_MMAP)
    template<::uwvm2::extension::memtag::opcode Operation, bool OneGranule, bool UseBmi2,
             uwvm_interpreter_translate_option_t Option, ::std::size_t Pos, unsigned TagStart, uwvm_int_stack_top_type... Type>
        requires(Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_adm16_alloc_imm_cached(Type... args) UWVM_THROWS
    {
        memtag_details::execute_adm16_alloc_imm_cached<Operation, OneGranule, UseBmi2, Option, Pos, TagStart>(args...);
        uwvm_interpreter_opfunc_t<Type...> next{};
        ::std::memcpy(::std::addressof(next), args...[0], sizeof(next));
        UWVM_MUSTTAIL return next(args...);
    }
    template<::uwvm2::extension::memtag::opcode Operation, bool OneGranule, bool UseBmi2,
             uwvm_interpreter_translate_option_t Option, ::std::size_t Pos, unsigned TagStart, uwvm_int_stack_top_type... Type>
        requires(!Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_adm16_alloc_imm_cached(Type&... args) UWVM_THROWS
    { memtag_details::execute_adm16_alloc_imm_cached<Operation, OneGranule, UseBmi2, Option, Pos, TagStart>(args...); }
#endif


    template<::std::unsigned_integral Address, typename Value, ::std::size_t Bytes, bool Signed, bool Store,
             memtag_details::scalar_policy Policy, uwvm_interpreter_translate_option_t Option, ::std::size_t ValuePos, ::std::size_t AddressPos,
             uwvm_int_stack_top_type... Type>
        requires(Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_scalar_cached(Type... args) UWVM_THROWS
    {
        memtag_details::execute_scalar_cached<Address,Value,Bytes,Signed,Store,Policy,Option,ValuePos,AddressPos>(args...);
        uwvm_interpreter_opfunc_t<Type...> next{};
        ::std::memcpy(::std::addressof(next),args...[0],sizeof(next));
        UWVM_MUSTTAIL return next(args...);
    }
    template<::std::unsigned_integral Address, typename Value, ::std::size_t Bytes, bool Signed, bool Store,
             memtag_details::scalar_policy Policy, uwvm_interpreter_translate_option_t Option, ::std::size_t ValuePos, ::std::size_t AddressPos,
             uwvm_int_stack_top_type... Type>
        requires(!Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_scalar_cached(Type&... args) UWVM_THROWS
    { memtag_details::execute_scalar_cached<Address,Value,Bytes,Signed,Store,Policy,Option,ValuePos,AddressPos>(args...); }

    template<uwvm_interpreter_translate_option_t Option, uwvm_int_stack_top_type... Type>
        requires(Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_fast_dispatch(Type... args) UWVM_THROWS
    {
        args...[0] += sizeof(uwvm_interpreter_opfunc_t<Type...>);
        auto const memory{details::read_imm<memtag_details::native_memory_t*>(args...[0])};
        auto const action{details::read_imm<memtag_details::action_t>(args...[0])};
        auto const immediate{details::read_imm<::std::uint64_t>(args...[0])};
        action(*memory, args...[1], immediate);
        uwvm_interpreter_opfunc_t<Type...> next{};
        ::std::memcpy(::std::addressof(next), args...[0], sizeof(next));
        UWVM_MUSTTAIL return next(args...);
    }
    template<uwvm_interpreter_translate_option_t Option, uwvm_int_stack_top_type... Type>
        requires(!Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_fast_dispatch(Type&... args) UWVM_THROWS
    {
        args...[0] += sizeof(uwvm_interpreter_opfunc_byref_t<Type...>);
        auto const memory{details::read_imm<memtag_details::native_memory_t*>(args...[0])};
        auto const action{details::read_imm<memtag_details::action_t>(args...[0])};
        auto const immediate{details::read_imm<::std::uint64_t>(args...[0])};
        action(*memory, args...[1], immediate);
    }
    template<uwvm_interpreter_translate_option_t Option, bool CheckTags, uwvm_int_stack_top_type... Type>
        requires(Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_dispatch(Type... args) UWVM_THROWS
    {
        args...[0] += sizeof(uwvm_interpreter_opfunc_t<Type...>);
        auto const memory{details::read_imm<memtag_details::native_memory_t*>(args...[0])};
        auto const action{details::read_imm<memtag_details::action_t>(args...[0])};
        auto const immediate{details::read_imm<::std::uint64_t>(args...[0])};
        { ::uwvm2::extension::memtag::scoped_access_checks checks{CheckTags}; action(*memory,args...[1],immediate); }
        uwvm_interpreter_opfunc_t<Type...> next{};
        ::std::memcpy(::std::addressof(next),args...[0],sizeof(next));
        UWVM_MUSTTAIL return next(args...);
    }
    template<uwvm_interpreter_translate_option_t Option, bool CheckTags, uwvm_int_stack_top_type... Type>
        requires(!Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_dispatch(Type&... args) UWVM_THROWS
    {
        args...[0] += sizeof(uwvm_interpreter_opfunc_byref_t<Type...>);
        auto const memory{details::read_imm<memtag_details::native_memory_t*>(args...[0])};
        auto const action{details::read_imm<memtag_details::action_t>(args...[0])};
        auto const immediate{details::read_imm<::std::uint64_t>(args...[0])};
        { ::uwvm2::extension::memtag::scoped_access_checks checks{CheckTags}; action(*memory,args...[1],immediate); }
    }
    template<uwvm_interpreter_translate_option_t Option, uwvm_int_stack_top_type... Type>
        requires(Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_boundary(Type... args) UWVM_THROWS
    {
        args...[0] += sizeof(uwvm_interpreter_opfunc_t<Type...>);
        auto const module{details::read_imm<::std::uint64_t>(args...[0])};
        auto const function{details::read_imm<::std::uint64_t>(args...[0])};
        auto const offset{details::read_imm<::std::uint64_t>(args...[0])};
        auto const flags{details::read_imm<unsigned>(args...[0])};
        ::uwvm2::runtime::memtag::deferred::boundary(module,function,offset,flags);
        uwvm_interpreter_opfunc_t<Type...> next{};
        ::std::memcpy(::std::addressof(next),args...[0],sizeof(next));
        UWVM_MUSTTAIL return next(args...);
    }
    template<uwvm_interpreter_translate_option_t Option, uwvm_int_stack_top_type... Type>
        requires(!Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_boundary(Type&... args) UWVM_THROWS
    {
        args...[0] += sizeof(uwvm_interpreter_opfunc_byref_t<Type...>);
        auto const module{details::read_imm<::std::uint64_t>(args...[0])};
        auto const function{details::read_imm<::std::uint64_t>(args...[0])};
        auto const offset{details::read_imm<::std::uint64_t>(args...[0])};
        auto const flags{details::read_imm<unsigned>(args...[0])};
        ::uwvm2::runtime::memtag::deferred::boundary(module,function,offset,flags);
    }
    // Software-only pure-control boundary: evidence already carries its source.
    // Host/GC/atomic and hardware-async sites retain the complete boundary op.
    template<uwvm_interpreter_translate_option_t Option,uwvm_int_stack_top_type... Type>
        requires(Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_poll(Type... args) UWVM_THROWS
    {
        args...[0]+=sizeof(uwvm_interpreter_opfunc_t<Type...>);
        ::uwvm2::runtime::memtag::deferred::poll(true);
        uwvm_interpreter_opfunc_t<Type...> next{};
        ::std::memcpy(::std::addressof(next),args...[0],sizeof(next));
        UWVM_MUSTTAIL return next(args...);
    }
    template<uwvm_interpreter_translate_option_t Option,uwvm_int_stack_top_type... Type>
        requires(!Option.is_tail_call)
    UWVM_INTERPRETER_OPFUNC_HOT_MACRO inline constexpr void uwvmint_memtag_poll(Type&... args) UWVM_THROWS
    {
        args...[0]+=sizeof(uwvm_interpreter_opfunc_byref_t<Type...>);
        ::uwvm2::runtime::memtag::deferred::poll(true);
    }
    namespace translate
    {

        namespace details::memtag_scalar
        {
            template<typename Address,typename Value,::std::size_t Bytes,bool Signed,bool Store,memtag_details::scalar_policy Policy>
            struct operation
            {
                template<uwvm_interpreter_translate_option_t O,::std::size_t ValuePos,::std::size_t AddrPos,uwvm_int_stack_top_type... T>
                inline static constexpr uwvm_interpreter_opfunc_t<T...> choose() noexcept
                { return uwvmint_memtag_scalar_cached<Address,Value,Bytes,Signed,Store,Policy,O,ValuePos,AddrPos,T...>; }
                struct one
                {
                    template<uwvm_interpreter_translate_option_t O,::std::size_t Pos,uwvm_int_stack_top_type... T>
                    inline static constexpr uwvm_interpreter_opfunc_t<T...> fptr() noexcept
                    { return operation::template choose<O,Pos,Pos,T...>(); }
                };
                struct two
                {
                    template<uwvm_interpreter_translate_option_t O,::std::size_t ValuePos,::std::size_t AddrPos,uwvm_int_stack_top_type... T>
                    inline static constexpr uwvm_interpreter_opfunc_t<T...> fptr() noexcept
                    { return operation::template choose<O,ValuePos,AddrPos,T...>(); }
                };
                struct value_only
                {
                    template<uwvm_interpreter_translate_option_t O,::std::size_t Pos,uwvm_int_stack_top_type... T>
                    inline static constexpr uwvm_interpreter_opfunc_t<T...> fptr() noexcept
                    { return operation::template choose<O,Pos,0uz,T...>(); }
                };
                struct address_only
                {
                    template<uwvm_interpreter_translate_option_t O,::std::size_t Pos,uwvm_int_stack_top_type... T>
                    inline static constexpr uwvm_interpreter_opfunc_t<T...> fptr() noexcept
                    { return operation::template choose<O,0uz,Pos,T...>(); }
                };
            };
        }

        template<::std::unsigned_integral Address,typename Value,::std::size_t Bytes,bool Signed,bool Store,memtag_details::scalar_policy Policy,
                 uwvm_interpreter_translate_option_t Option,uwvm_int_stack_top_type... Type>
        [[nodiscard]] inline constexpr auto get_uwvmint_memtag_scalar_cached_from_tuple(
            uwvm_interpreter_stacktop_currpos_t const& positions,details::op_details::native_memory_t const&,
            ::uwvm2::utils::container::tuple<Type...> const&) noexcept
        {
            namespace op=details::op_details;
            using wasm_address=::std::conditional_t<sizeof(Address)==4u,op::wasm_i32,op::wasm_i64>;
            if constexpr(!Option.is_tail_call)
            { return static_cast<uwvm_interpreter_opfunc_byref_t<Type...>>(
                uwvmint_memtag_scalar_cached<Address,Value,Bytes,Signed,Store,Policy,Option,0uz,0uz,Type...>); }
            else
            {
                using operations=details::memtag_scalar::operation<Address,Value,Bytes,Signed,Store,Policy>;
                constexpr auto value_begin{op::stacktop_range_begin_pos<Option,Value>()};
                constexpr auto value_end{op::stacktop_range_end_pos<Option,Value>()};
                constexpr auto address_begin{op::stacktop_range_begin_pos<Option,wasm_address>()};
                constexpr auto address_end{op::stacktop_range_end_pos<Option,wasm_address>()};
                // Bounds and tag policy were selected by the emitter. Only the register positions vary here.
                if constexpr(Policy==memtag_details::scalar_policy::adm16_live_local ||
                             Policy==memtag_details::scalar_policy::adm16_enforcing_local ||
                             Policy==memtag_details::scalar_policy::adm16_hw_local ||
                             Policy==memtag_details::scalar_policy::adm16_live_local_disp ||
                             Policy==memtag_details::scalar_policy::adm16_enforcing_local_disp ||
                             Policy==memtag_details::scalar_policy::adm16_hw_local_disp ||
                             Policy==memtag_details::scalar_policy::adm16_const_verified_load)
                { return details::select_stacktop_fptr_or_default<Option,value_begin,value_end,typename operations::value_only,Type...>(
                    details::stacktop_currpos_memory<Value>(positions)); }
                else if constexpr(Policy==memtag_details::scalar_policy::adm16_live_local2 ||
                                  Policy==memtag_details::scalar_policy::adm16_enforcing_local2 ||
                                  Policy==memtag_details::scalar_policy::adm16_hw_local2 ||
                                  Policy==memtag_details::scalar_policy::adm16_live_local2_disp ||
                                  Policy==memtag_details::scalar_policy::adm16_enforcing_local2_disp ||
                                  Policy==memtag_details::scalar_policy::adm16_hw_local2_disp)
                { return operations::template choose<Option,0uz,0uz,Type...>(); }
                else if constexpr(Store)
                { return details::select_binary_fptr<Option,Value,wasm_address,value_begin,value_end,address_begin,address_end,
                    typename operations::one,typename operations::two,typename operations::address_only,Type...>(positions); }
                else
                { return details::select_unary_fptr<Option,wasm_address,Value,address_begin,address_end,value_begin,value_end,
                    typename operations::one,typename operations::two,typename operations::value_only,Type...>(positions); }
            }
        }

        namespace details::memtag_adm16_op
        {
            template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
            struct unary_selector
            {
                template<uwvm_interpreter_translate_option_t O, ::std::size_t Pos, uwvm_int_stack_top_type... T>
                inline static constexpr uwvm_interpreter_opfunc_t<T...> fptr() noexcept
                { return uwvmint_memtag_adm16_unary_cached<Operation, O, Pos, TagStart, T...>; }
            };
            template<::uwvm2::extension::memtag::opcode Operation, bool UseBmi2, unsigned TagStart = 60u>
            struct binary_selector
            {
                template<uwvm_interpreter_translate_option_t O, ::std::size_t Pos, uwvm_int_stack_top_type... T>
                inline static constexpr uwvm_interpreter_opfunc_t<T...> fptr() noexcept
                { return uwvmint_memtag_adm16_binary_cached<Operation, UseBmi2, O, Pos, TagStart, T...>; }
            };
#if defined(UWVM_SUPPORT_MMAP)
            template<::uwvm2::extension::memtag::opcode Operation, bool OneGranule, bool UseBmi2, unsigned TagStart = 60u>
            struct alloc_imm_selector
            {
                template<uwvm_interpreter_translate_option_t O, ::std::size_t Pos, uwvm_int_stack_top_type... T>
                inline static constexpr uwvm_interpreter_opfunc_t<T...> fptr() noexcept
                { return uwvmint_memtag_adm16_alloc_imm_cached<Operation, OneGranule, UseBmi2, O, Pos, TagStart, T...>; }
            };
#endif
        }

        template<::uwvm2::extension::memtag::opcode Operation, uwvm_interpreter_translate_option_t Option,
                 unsigned TagStart = 60u, uwvm_int_stack_top_type... Type>
        [[nodiscard]] inline constexpr auto get_uwvmint_memtag_adm16_unary_cached_from_tuple(
            uwvm_interpreter_stacktop_currpos_t const& positions, ::uwvm2::utils::container::tuple<Type...> const&) noexcept
        {
            namespace op = details::op_details;
            if constexpr(!Option.is_tail_call)
            { return static_cast<uwvm_interpreter_opfunc_byref_t<Type...>>(
                uwvmint_memtag_adm16_unary_cached<Operation, Option, 0uz, TagStart, Type...>); }
            else
            {
                constexpr auto begin{op::stacktop_range_begin_pos<Option, op::wasm_i64>()};
                constexpr auto end{op::stacktop_range_end_pos<Option, op::wasm_i64>()};
                return details::select_stacktop_fptr_or_default<Option, begin, end,
                    details::memtag_adm16_op::unary_selector<Operation, TagStart>, Type...>(positions.i64_stack_top_curr_pos);
            }
        }

        template<::uwvm2::extension::memtag::opcode Operation, bool UseBmi2, uwvm_interpreter_translate_option_t Option,
                 unsigned TagStart = 60u, uwvm_int_stack_top_type... Type>
        [[nodiscard]] inline constexpr auto get_uwvmint_memtag_adm16_binary_cached_from_tuple(
            uwvm_interpreter_stacktop_currpos_t const& positions, ::uwvm2::utils::container::tuple<Type...> const&) noexcept
        {
            namespace op = details::op_details;
            if constexpr(!Option.is_tail_call)
            { return static_cast<uwvm_interpreter_opfunc_byref_t<Type...>>(
                uwvmint_memtag_adm16_binary_cached<Operation, UseBmi2, Option, 0uz, TagStart, Type...>); }
            else
            {
                constexpr auto begin{op::stacktop_range_begin_pos<Option, op::wasm_i64>()};
                constexpr auto end{op::stacktop_range_end_pos<Option, op::wasm_i64>()};
                return details::select_stacktop_fptr_or_default<Option, begin, end,
                    details::memtag_adm16_op::binary_selector<Operation, UseBmi2, TagStart>, Type...>(positions.i64_stack_top_curr_pos);
            }
        }

#if defined(UWVM_SUPPORT_MMAP)
        template<::uwvm2::extension::memtag::opcode Operation, bool OneGranule, bool UseBmi2,
                 uwvm_interpreter_translate_option_t Option, unsigned TagStart = 60u, uwvm_int_stack_top_type... Type>
        [[nodiscard]] inline constexpr auto get_uwvmint_memtag_adm16_alloc_imm_cached_from_tuple(
            uwvm_interpreter_stacktop_currpos_t const& positions, ::uwvm2::utils::container::tuple<Type...> const&) noexcept
        {
            namespace op = details::op_details;
            if constexpr(!Option.is_tail_call)
            { return static_cast<uwvm_interpreter_opfunc_byref_t<Type...>>(
                uwvmint_memtag_adm16_alloc_imm_cached<Operation, OneGranule, UseBmi2, Option, 0uz, TagStart, Type...>); }
            else
            {
                constexpr auto begin{op::stacktop_range_begin_pos<Option, op::wasm_i64>()};
                constexpr auto end{op::stacktop_range_end_pos<Option, op::wasm_i64>()};
                return details::select_stacktop_fptr_or_default<Option, begin, end,
                    details::memtag_adm16_op::alloc_imm_selector<Operation, OneGranule, UseBmi2, TagStart>, Type...>(positions.i64_stack_top_curr_pos);
            }
        }
#endif

        template<uwvm_interpreter_translate_option_t Option, uwvm_int_stack_top_type... Type>
        inline constexpr auto get_uwvmint_memtag_fast_dispatch_from_tuple(::uwvm2::utils::container::tuple<Type...>) noexcept
        {
            if constexpr(Option.is_tail_call)
            { return static_cast<uwvm_interpreter_opfunc_t<Type...>>(uwvmint_memtag_fast_dispatch<Option, Type...>); }
            else
            { return static_cast<uwvm_interpreter_opfunc_byref_t<Type...>>(uwvmint_memtag_fast_dispatch<Option, Type...>); }
        }
        template<uwvm_interpreter_translate_option_t Option, uwvm_int_stack_top_type... Type>
        inline constexpr auto get_uwvmint_memtag_dispatch_from_tuple(::uwvm2::utils::container::tuple<Type...>, bool check_tags=true) noexcept
        {
            if constexpr(Option.is_tail_call)
            { return check_tags ? static_cast<uwvm_interpreter_opfunc_t<Type...>>(uwvmint_memtag_dispatch<Option,true,Type...>) :
                     static_cast<uwvm_interpreter_opfunc_t<Type...>>(uwvmint_memtag_dispatch<Option,false,Type...>); }
            else
            { return check_tags ? static_cast<uwvm_interpreter_opfunc_byref_t<Type...>>(uwvmint_memtag_dispatch<Option,true,Type...>) :
                     static_cast<uwvm_interpreter_opfunc_byref_t<Type...>>(uwvmint_memtag_dispatch<Option,false,Type...>); }
        }
        template<uwvm_interpreter_translate_option_t Option,uwvm_int_stack_top_type... Type>
        inline constexpr auto get_uwvmint_memtag_poll_from_tuple(::uwvm2::utils::container::tuple<Type...>) noexcept
        {
            if constexpr(Option.is_tail_call)
            { return static_cast<uwvm_interpreter_opfunc_t<Type...>>(uwvmint_memtag_poll<Option,Type...>); }
            else
            { return static_cast<uwvm_interpreter_opfunc_byref_t<Type...>>(uwvmint_memtag_poll<Option,Type...>); }
        }
        template<uwvm_interpreter_translate_option_t Option, uwvm_int_stack_top_type... Type>
        inline constexpr auto get_uwvmint_memtag_boundary_from_tuple(::uwvm2::utils::container::tuple<Type...>) noexcept
        {
            if constexpr(Option.is_tail_call)
            { return static_cast<uwvm_interpreter_opfunc_t<Type...>>(uwvmint_memtag_boundary<Option,Type...>); }
            else
            { return static_cast<uwvm_interpreter_opfunc_byref_t<Type...>>(uwvmint_memtag_boundary<Option,Type...>); }
        }
    }
}
#endif
#ifndef UWVM_MODULE
# include <uwvm2/uwvm/runtime/macro/pop_macros.h>
# include <uwvm2/runtime/compiler/uwvm_int/macro/pop_macros.h>
# include <uwvm2/utils/macro/pop_macros.h>
#endif
