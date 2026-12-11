/*************************************************************
 * UlteSoft WebAssembly Virtual Machine (Version 2)          *
 * Copyright (c) 2025-present UlteSoft. All rights reserved. *
 * Licensed under the APL-2.0 License (see LICENSE file).    *
 *************************************************************/
#pragma once
#ifndef UWVM_MODULE
# include <array>
# include <cerrno>
# include <cstddef>
# include <cstdint>
# include <uwvm2/extension/memtag/instruction.h>
# include <uwvm2/utils/macro/push_macros.h>
# if defined(__linux__)
#  include <pthread.h>
#  include <uwvm2/utils/control/posix_abi.h>
# endif
#endif
#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif
UWVM_MODULE_EXPORT namespace uwvm2::runtime::memtag
{
    namespace details
    {
        struct tag_entropy_buffer
        {
#if defined(UWVM_TEST)
            ::std::array<::std::uint8_t,256u> bytes{};
#else
            ::std::array<::std::uint8_t,4096u> bytes{};
#endif
            ::std::size_t position{bytes.size()};
        };
        // VM-private OS entropy; no guest interface permission or address controls
        // this state. Buffering avoids a syscall per random-tag instruction.
        inline constinit thread_local tag_entropy_buffer entropy_buffer{};
#if defined(UWVM_TEST) && defined(__linux__)
        inline ::ssize_t (*entropy_read_test_hook)(void*, ::std::size_t, unsigned){};
#endif
#if defined(__linux__)
        inline void discard_entropy_after_fork() noexcept
        { entropy_buffer.position = entropy_buffer.bytes.size(); }
#endif
    }

    // Called before borrowing a native memory, never while holding its grow pin.
    // Entropy failure is explicit: no time/address/counter fallback can turn a
    // failed host entropy source into predictable allocation tags.
    [[nodiscard]] inline bool next_native_random_tag(::std::uint8_t& tag) noexcept
    {
#if defined(__linux__)
        auto& buffer{details::entropy_buffer};
        if(buffer.position == buffer.bytes.size()) [[unlikely]]
        {
            static bool const fork_hook_registered{
                ::pthread_atfork(nullptr,nullptr,details::discard_entropy_after_fork) == 0};
            if(!fork_hook_registered) { return false; }
            ::std::size_t read{};
            while(read != buffer.bytes.size())
            {
                auto const result{
#if defined(UWVM_TEST)
                    details::entropy_read_test_hook != nullptr ?
                        details::entropy_read_test_hook(buffer.bytes.data()+read,buffer.bytes.size()-read,0u) :
#endif
                        ::uwvm2::utils::control::posix_abi::getrandom_noexcept(
                            buffer.bytes.data()+read,buffer.bytes.size()-read,0u)};
                if(result < 0)
                {
                    if(errno == EINTR) { continue; }
                    return false;
                }
                if(result == 0 || static_cast<::std::size_t>(result) > buffer.bytes.size()-read) { return false; }
                read += static_cast<::std::size_t>(result);
            }
            buffer.position = 0u;
        }
        tag = buffer.bytes[buffer.position++];
        return true;
#else
        static_cast<void>(tag);
        return false;
#endif
    }
    struct tag_entropy_observer
    {
        void* context{};
        bool (*next)(void*,::std::uint8_t&,bool(*)(::std::uint8_t&) noexcept) noexcept{};
    };
    inline constinit thread_local tag_entropy_observer const* current_tag_entropy_observer{};
    [[nodiscard]] inline bool next_random_tag(::std::uint8_t& tag) noexcept
    {
        auto* actual=current_tag_entropy_observer;
        return actual?actual->next(actual->context,tag,next_native_random_tag):next_native_random_tag(tag);
    }
    // The private allocation bridge can consume a complete native draw inside a
    // pinned snapshot only when it needs neither a callback nor a buffer refill.
    // position is exhausted until the atfork discard hook and OS refill succeed.
    // A speculative selection may leave this word for the full transition,
    // which owns rejection sampling and its retry budget. accept cannot refill
    // entropy or call outside the current owner snapshot.
    template<typename Accept>
    [[nodiscard,gnu::always_inline]] inline bool try_buffered_allocation_entropy_if(Accept&& accept) noexcept
    {
#if defined(__linux__)
        auto& buffer{details::entropy_buffer};
        if(current_tag_entropy_observer || buffer.position > buffer.bytes.size()-2u) { return false; }
        auto const pos{buffer.position};
        auto const word{static_cast<::std::uint16_t>(buffer.bytes[pos] | (unsigned(buffer.bytes[pos+1u]) << 8u))};
        if(!accept(word)) { return false; }
        buffer.position=pos+2u;
        return true;
#else
        static_cast<void>(accept);
        return false;
#endif
    }
    [[nodiscard,gnu::always_inline]] inline bool try_peek_buffered_allocation_entropy(::std::uint16_t& word, ::std::size_t& pos) noexcept
    {
#if defined(__linux__)
        auto const& buffer{details::entropy_buffer};
        if(current_tag_entropy_observer || buffer.position > buffer.bytes.size() - 2u) [[unlikely]] { return false; }
        pos = buffer.position;
        word = static_cast<::std::uint16_t>(buffer.bytes[pos] | (unsigned(buffer.bytes[pos + 1u]) << 8u));
        return true;
#else
        static_cast<void>(word);
        static_cast<void>(pos);
        return false;
#endif
    }
    [[gnu::always_inline]] inline void commit_buffered_allocation_entropy(::std::size_t pos) noexcept
    {
#if defined(__linux__)
        details::entropy_buffer.position = pos + 2u;
#else
        static_cast<void>(pos);
#endif
    }
    [[nodiscard,gnu::always_inline]] inline bool try_buffered_random_byte(::std::uint8_t& out) noexcept
    {
#if defined(__linux__)
        auto& buffer{details::entropy_buffer};
        if(current_tag_entropy_observer || buffer.position >= buffer.bytes.size()) [[unlikely]] { return false; }
        out = buffer.bytes[buffer.position++];
        return true;
#else
        static_cast<void>(out);
        return false;
#endif
    }
    [[nodiscard]] inline bool try_buffered_allocation_entropy(::std::uint16_t& word) noexcept
    {
        return try_buffered_allocation_entropy_if([&](::std::uint16_t candidate) noexcept
        { word=candidate; return true; });
    }
    /// @brief Draw a uniform nonzero allocation tag for a newly instantiated linear global.
    /// @details Each draw passes through the same entropy source as a random-tag instruction.
    /// Worker recording and replay therefore observe every rejected byte in order. Independent
    /// uniform bytes exhaust 32 draws with probability 2^-128 at either address width.
    /// A source failure or exhaustion leaves the destination unmodified.
    [[nodiscard]] inline bool next_nonzero_global_tag(::uwvm2::extension::memtag::address_width width,
                                                      ::std::uint8_t& tag) noexcept
    {
        namespace mt = ::uwvm2::extension::memtag;
        ::std::uint8_t mask{};
        switch(width)
        {
            case mt::address_width::i32: mask = mt::memory32_geometry.tag_value_mask; break;
            case mt::address_width::i64: mask = mt::memory64_software_geometry.tag_value_mask; break;
            default: return false;
        }
        for(unsigned attempt{}; attempt != 32u; ++attempt)
        {
            ::std::uint8_t byte{};
            if(!next_random_tag(byte)) { return false; }
            auto const candidate{static_cast<::std::uint8_t>(byte & mask)};
            if(candidate != 0u) { tag = candidate; return true; }
        }
        return false;
    }
}
#ifndef UWVM_MODULE
# include <uwvm2/utils/macro/pop_macros.h>
#endif
