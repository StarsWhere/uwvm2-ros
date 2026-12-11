/*************************************************************
 * UlteSoft WebAssembly Virtual Machine (Version 2)           *
 * Copyright (c) 2025-present UlteSoft. All rights reserved.   *
 * Licensed under the APL-2.0 License (see LICENSE file).      *
 *************************************************************/
#pragma once
#ifndef UWVM_MODULE
# include <cstddef>
# include <cstdint>
# include <limits>
# include "execution_policy.h"
# include "hardware_mtt.h"
# include "instruction.h"
# if defined(__linux__) && defined(__aarch64__)
#  include <cerrno>
#  include <csignal>
#  include <pthread.h>
#  include <sys/auxv.h>
#  include <sys/mman.h>
#  include <sys/prctl.h>
# elif defined(__APPLE__) && defined(__aarch64__)
#  include <sys/sysctl.h>
# endif
#endif
#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif
UWVM_MODULE_EXPORT namespace uwvm2::extension::memtag::hardware_mte
{
    enum class setup_error : unsigned
    {
        none, unsupported, invalid_configuration, thread_control_failed,
        thread_mode_not_synchronous, protection_failed, thread_mode_mismatch,
        thread_signal_mask_query_failed, thread_fault_signal_blocked
    };
    struct setup_result
    {
        setup_error error{};
        int system_error{};
        [[nodiscard]] constexpr explicit operator bool() const noexcept { return error == setup_error::none; }
    };
    // Linux UAPI values are stable even when compiling against older sysroots.
    inline constexpr int protection_flag{0x20};
    inline constexpr unsigned long hwcap2_mte{1ul << 18u};
    inline constexpr unsigned long hwcap2_mte3{1ul << 22u};
    inline constexpr unsigned long hwcap3_mte_far{1ul << 0u};
    inline constexpr unsigned long hwcap3_mte_store_only{1ul << 1u};
    inline constexpr unsigned long pr_mte_tcf_sync{2ul};
    inline constexpr unsigned long pr_mte_tcf_async{4ul};
    inline constexpr unsigned long pr_mte_tcf_asymm{pr_mte_tcf_sync | pr_mte_tcf_async};
    inline constexpr unsigned long pr_mte_store_only{1ul << 19u};
    enum class thread_fault_mode : unsigned { sync, async, asymm };
    struct capabilities
    {
        unsigned minimum_architectural_version{};
        bool checked_mappings{}, asymmetric_faults{}, tagged_fault_address{}, store_only_checking{};
        unsigned dczid_block_bytes{};
        bool canonical_tags{}, no_address_tags{}, darwin_emte_detected{};
    };
    [[nodiscard]] constexpr unsigned decode_dczid_block_bytes(::std::uint64_t dczid) noexcept
    {
        if((dczid & 16u) != 0u) { return 0u; }
        auto const bs{static_cast<unsigned>(dczid & 15u)};
        if(bs < 2u || bs > 9u) { return 0u; }
        return 4u << bs;
    }
    // Linux exposes OS-usable capabilities, not a CPU marketing name. A
    // FEAT_MTE-only instruction set is insufficient for checked allocations.
    // MTE4 subfeatures are independent facts; do not infer all of MTE4 merely
    // from one HWCAP3 bit or infer availability from LLVM's +mte feature alone.
    [[nodiscard]] constexpr capabilities decode_capabilities(unsigned long hwcap2,unsigned long hwcap3) noexcept
    {
        capabilities result{};
        result.checked_mappings=(hwcap2&hwcap2_mte)!=0u;
        if(!result.checked_mappings) { return result; }
        result.asymmetric_faults=(hwcap2&hwcap2_mte3)!=0u;
        result.minimum_architectural_version=result.asymmetric_faults?3u:2u;
        result.tagged_fault_address=(hwcap3&hwcap3_mte_far)!=0u;
        result.store_only_checking=(hwcap3&hwcap3_mte_store_only)!=0u;
        // These advertised features imply the relevant MTE4 functionality;
        // canonical tags/OS allocator integration remain separate capabilities.
        if(result.tagged_fault_address || result.store_only_checking) { result.minimum_architectural_version=4u; }
        return result;
    }
    // Apple Silicon EMTE (Enhanced MTE == Armv8.9-A / Armv9.4-A FEAT_MTE4, shipped
    // on Apple M5 / A19+) advertises silicon subfeatures via sysctlbyname under
    // hw.optional.arm.FEAT_MTE4, FEAT_MTE2, FEAT_MTE_STORE_ONLY,
    // FEAT_MTE_CANONICAL_TAGS, and FEAT_MTE_NO_ADDRESS_TAGS. Unlike Linux
    // PROT_MTE + prctl + recoverable SEGV_MTESERR, Darwin XNU MIE gates
    // VM_FLAGS_MTE (0x2000) behind the hardened-process checked-allocations
    // entitlement and enforces fatal kernel EXC_ARM_MTE / EXC_GUARD exceptions
    // (no async/asymm TCF). Without an entitled Mach VM linear-memory mapping,
    // checked_mappings remains false so `auto` selects fast AArch64 Software MTE
    // while reporting accurate FEAT_MTE4 silicon capabilities.
    [[nodiscard]] constexpr capabilities decode_darwin_emte_capabilities(
        bool feat_mte4, bool feat_mte2, bool feat_store_only,
        bool feat_canonical_tags, bool feat_no_address_tags,
        bool vm_mte_entitled = false, unsigned dczid_bytes = 0u) noexcept
    {
        capabilities result{};
        result.darwin_emte_detected = feat_mte4;
        if(!feat_mte4 && !feat_mte2) { return result; }
        result.minimum_architectural_version = feat_mte4 ? 4u : 2u;
        result.tagged_fault_address = feat_mte4;
        result.canonical_tags = feat_mte4 || feat_canonical_tags;
        result.no_address_tags = feat_mte4 || feat_no_address_tags;
        result.asymmetric_faults = false;
        result.checked_mappings = vm_mte_entitled;
        result.store_only_checking = vm_mte_entitled && (feat_mte4 || feat_store_only);
        result.dczid_block_bytes = dczid_bytes;
        return result;
    }
    [[nodiscard]] constexpr bool can_select_hardware_backend(
        capabilities const& caps, owner_backend requested,
        bool reserved_backend, bool logging, bool store_only) noexcept
    {
        return (requested == owner_backend::arm_mte || requested == owner_backend::automatic) &&
            reserved_backend && !logging && caps.checked_mappings &&
            (!store_only || caps.store_only_checking);
    }
    [[nodiscard]] inline capabilities query_capabilities() noexcept
    {
#if defined(__linux__) && defined(__aarch64__)
        static capabilities const cached{[]() noexcept
        {
            auto result{decode_capabilities(::getauxval(26 /* AT_HWCAP2 */),::getauxval(29 /* AT_HWCAP3 */))};
            if(result.checked_mappings)
            {
                ::std::uint64_t dczid{};
                asm volatile("mrs %0, dczid_el0" : "=r"(dczid));
                result.dczid_block_bytes=decode_dczid_block_bytes(dczid);
            }
            return result;
        }()};
        return cached;
#elif defined(__APPLE__) && defined(__aarch64__)
        static capabilities const cached{[]() noexcept
        {
            auto const flag = [](char const* name) noexcept -> bool
            {
                int v{};
                ::std::size_t n{sizeof(v)};
                return ::sysctlbyname(name, &v, &n, nullptr, 0) == 0 && v != 0;
            };
            bool const mte4{flag("hw.optional.arm.FEAT_MTE4")};
            bool const mte2{flag("hw.optional.arm.FEAT_MTE2")};
            bool const store_only{flag("hw.optional.arm.FEAT_MTE_STORE_ONLY")};
            bool const canonical{flag("hw.optional.arm.FEAT_MTE_CANONICAL_TAGS")};
            bool const no_addr_tags{flag("hw.optional.arm.FEAT_MTE_NO_ADDRESS_TAGS")};
            unsigned dczid_bytes{};
            if(mte4 || mte2)
            {
                ::std::uint64_t dczid{};
                asm volatile("mrs %0, dczid_el0" : "=r"(dczid));
                dczid_bytes = decode_dczid_block_bytes(dczid);
            }
            return decode_darwin_emte_capabilities(mte4, mte2, store_only, canonical, no_addr_tags, false, dczid_bytes);
        }()};
        return cached;
#else
        return {};
#endif
    }
    [[nodiscard]] inline bool supported() noexcept
    {
        return query_capabilities().checked_mappings;
    }
    [[nodiscard]] inline unsigned dczid_block_bytes() noexcept
    {
        return query_capabilities().dczid_block_bytes;
    }
    [[nodiscard]] inline bool backend_available(owner_backend requested) noexcept
    {
        if(requested == owner_backend::x86_mtt) { return hardware_mtt::supported(); }
        return requested != owner_backend::arm_mte || supported();
    }

    // Request the selected fault mode, then verify the kernel's accepted control.
    // Neither a target triple nor a successful IR build proves OS activation.
    [[nodiscard]] inline setup_result enable_current_thread_mode(
        thread_fault_mode fault_mode, bool store_only = false) noexcept
    {
#if defined(__linux__) && defined(__aarch64__)
        auto const caps{query_capabilities()};
        if(!caps.checked_mappings || (store_only && !caps.store_only_checking)) { return {setup_error::unsupported}; }
        // MTE delivery belongs to this actual native execution thread. A
        // blocked SIGSEGV cannot satisfy our controlled fault boundary: sync
        // faults may take the kernel's default fatal action, while async
        // delivery cannot be relied on before the next host side effect.
        // Validate on EVERY entry, before changing prctl/TCO. Do not silently
        // change an embedder's signal mask or the process-wide disposition.
        ::sigset_t blocked{};
        auto const mask_error{::pthread_sigmask(SIG_BLOCK,nullptr,&blocked)};
        if(mask_error!=0) { return {setup_error::thread_signal_mask_query_failed,mask_error}; }
        auto const member{::sigismember(&blocked,SIGSEGV)};
        if(member<0) { return {setup_error::thread_signal_mask_query_failed,errno}; }
        if(member!=0) { return {setup_error::thread_fault_signal_blocked}; }
        unsigned long requested{pr_mte_tcf_sync};
        if(fault_mode == thread_fault_mode::async) { requested = pr_mte_tcf_async; }
        else if(fault_mode == thread_fault_mode::asymm) { requested = pr_mte_tcf_asymm; }
        unsigned long const store_flag{store_only ? pr_mte_store_only : 0ul};
        unsigned long const base_flags{1ul | requested | (0xfffeul << 3u) | store_flag};
        if(::prctl(55 /* PR_SET_TAGGED_ADDR_CTRL */, base_flags, 0ul, 0ul, 0ul) != 0)
        {
            if(fault_mode == thread_fault_mode::asymm &&
               ::prctl(55 /* PR_SET_TAGGED_ADDR_CTRL */, 1ul | pr_mte_tcf_sync | (0xfffeul << 3u) | store_flag, 0ul, 0ul, 0ul) == 0)
            {
                requested = pr_mte_tcf_sync;
            }
            else
            {
                return {setup_error::thread_control_failed, errno};
            }
        }
        auto const actual{::prctl(56 /* PR_GET_TAGGED_ADDR_CTRL */, 0ul, 0ul, 0ul, 0ul)};
        if(actual < 0) { return {setup_error::thread_control_failed, errno}; }
        auto const actual_u{static_cast<unsigned long>(actual)};
        auto const actual_tcf{actual_u & pr_mte_tcf_asymm};
        bool const mode_ok{fault_mode == thread_fault_mode::asymm
            ? ((actual_tcf & pr_mte_tcf_sync) != 0ul)
            : (actual_tcf == requested)};
        bool const store_ok{!store_only || (actual_u & pr_mte_store_only) != 0ul};
        if(!mode_ok || !store_ok || (actual&1)!=1)
        { return {fault_mode==thread_fault_mode::sync?setup_error::thread_mode_not_synchronous:setup_error::thread_mode_mismatch}; }
        // A host entry must not inherit a temporarily disabled PSTATE.TCO.
        asm volatile(".arch_extension memtag\nmsr tco, #0" ::: "memory");
        return {};
#else
        static_cast<void>(fault_mode);
        static_cast<void>(store_only);
        return {setup_error::unsupported};
#endif
    }
    [[nodiscard]] inline setup_result enable_current_thread(bool asynchronous) noexcept
    {
        return enable_current_thread_mode(asynchronous ? thread_fault_mode::async : thread_fault_mode::sync, false);
    }
    [[nodiscard]] inline setup_result enable_current_thread_sync() noexcept
    { return enable_current_thread(false); }
    [[nodiscard]] inline setup_result enable_current_thread_selected() noexcept
    {
        auto const mode{asymmetric_requested() ? thread_fault_mode::asymm :
            (asynchronous_requested() ? thread_fault_mode::async : thread_fault_mode::sync)};
        return enable_current_thread_mode(mode, store_only_requested());
    }
    [[nodiscard]] inline bool select_for_owner() noexcept
    { return hardware_checked_access_requested() && supported(); }
#if defined(__linux__) && defined(__aarch64__)
    // Signal-time ownership is a plain per-thread sig_atomic_t, never a heap
    // pointer or a Guest value. ASYNC has no address with which to find an owner.
    inline thread_local volatile ::std::sig_atomic_t asynchronous_execution_armed{};
    // Only a native recording scope may retain an asynchronous notification.
    // The signal handler writes plain TLS flags; no allocation, mutex, journal
    // access or stack unwinding occurs there. Delivery happens at a safe poll.
    inline thread_local volatile ::std::sig_atomic_t asynchronous_capture_armed{};
    inline thread_local volatile ::std::sig_atomic_t asynchronous_fault_observed{};
#endif
    inline void arm_asynchronous_execution() noexcept
    {
#if defined(__linux__) && defined(__aarch64__)
        if(hardware_checked_access_requested() && asynchronous_requested())
        { asynchronous_execution_armed=1; }
#endif
    }
    inline void disarm_asynchronous_execution() noexcept
    {
#if defined(__linux__) && defined(__aarch64__)
        asynchronous_execution_armed=0;
#endif
    }
    inline void synchronize_asynchronous_faults() noexcept
    {
#if defined(__linux__) && defined(__aarch64__)
        if(!asynchronous_execution_armed) { return; }
        // DSB without ST/LD completes earlier asynchronous tag-fault register
        // updates. A real EL0->EL1 transition makes Linux collect/deliver them
        // before the next host effect; do not rely on a libc cached getpid.
        register unsigned long number asm("x8"){172ul}; // __NR_getpid (AArch64)
        register unsigned long result asm("x0");
        asm volatile("dsb sy\nsvc #0" : "=r"(result) : "r"(number) : "memory","cc");
        (void)result;
#endif
    }
    // The MTE logical tag occupies bits 59:56. The complete data mapping
    // must fit below that byte; this is architectural representability, not a
    // guest quota or an alignment hint supplied by a module.
    [[nodiscard]] constexpr bool canonical_native_span(::std::uint64_t base,::std::uint64_t bytes) noexcept
    { constexpr ::std::uint64_t end{::std::uint64_t{1u}<<arm_mte_layout.host_start};return base<end && bytes<=end-base; }
    [[nodiscard]] inline setup_result protect_mapping(void* base, ::std::size_t bytes,
                                                       ::std::size_t page_size) noexcept
    {
#if defined(__linux__) && defined(__aarch64__)
        if(!supported()) { return {setup_error::unsupported}; }
        if(base == nullptr || page_size == 0u || (page_size & (page_size - 1u)) != 0u ||
           (reinterpret_cast<::std::uintptr_t>(base) & (page_size - 1u)) != 0u ||
           bytes > ::std::numeric_limits<::std::size_t>::max() - (page_size - 1u))
        { return {setup_error::invalid_configuration}; }
        auto const rounded{(bytes + page_size - 1u) & ~(page_size - 1u)};
        if(!canonical_native_span(reinterpret_cast<::std::uintptr_t>(base),rounded))
        { return {setup_error::invalid_configuration}; }
        if(rounded != 0u && ::mprotect(base, rounded, PROT_READ | PROT_WRITE | protection_flag) != 0)
        { return {setup_error::protection_failed, errno}; }
        return {};
#else
        static_cast<void>(base); static_cast<void>(bytes); static_cast<void>(page_size);
        return {setup_error::unsupported};
#endif
    }
    [[nodiscard]] inline ::std::byte* tagged_pointer(::std::byte* address, ::std::uint8_t tag) noexcept
    {
#if defined(__linux__) && defined(__aarch64__)
        auto const raw{reinterpret_cast<::std::uintptr_t>(address)};
        return reinterpret_cast<::std::byte*>((raw & 0x00ffffffffffffffull) |
            (static_cast<::std::uintptr_t>(tag & 15u) << arm_mte_layout.host_start));
#else
        static_cast<void>(tag); return address;
#endif
    }
    // Caller proves committed PROT_MTE memory and 16-byte alignment first.
    inline void store_tag(::std::byte* granule, ::std::uint8_t tag) noexcept
    {
#if defined(__linux__) && defined(__aarch64__)
        auto* const pointer{tagged_pointer(granule, tag)};
        asm volatile(".arch_extension memtag\nstg %0, [%0]" :: "r"(pointer) : "memory");
#else
        static_cast<void>(granule); static_cast<void>(tag);
#endif
    }
    inline void store_two_tags(::std::byte* granules, ::std::uint8_t tag) noexcept
    {
#if defined(__linux__) && defined(__aarch64__)
        auto* const pointer{tagged_pointer(granules, tag)};
        asm volatile(".arch_extension memtag\nst2g %0, [%0]" :: "r"(pointer) : "memory");
#else
        static_cast<void>(granules); static_cast<void>(tag);
#endif
    }
    inline void store_tag_zero(::std::byte* granule, ::std::uint8_t tag) noexcept
    {
#if defined(__linux__) && defined(__aarch64__)
        auto* const pointer{tagged_pointer(granule, tag)};
        asm volatile(".arch_extension memtag\nstzg %0, [%0]" :: "r"(pointer) : "memory");
#else
        static_cast<void>(granule); static_cast<void>(tag);
#endif
    }
    inline void store_two_tags_zero(::std::byte* granules, ::std::uint8_t tag) noexcept
    {
#if defined(__linux__) && defined(__aarch64__)
        auto* const pointer{tagged_pointer(granules, tag)};
        asm volatile(".arch_extension memtag\nstz2g %0, [%0]" :: "r"(pointer) : "memory");
#else
        static_cast<void>(granules); static_cast<void>(tag);
#endif
    }
    template<bool ZeroData = false>
    [[gnu::always_inline]] inline void store_tags_span(
        ::std::byte* granule_begin, ::std::size_t granule_count, ::std::uint8_t tag) noexcept
    {
#if defined(__linux__) && defined(__aarch64__)
        if(granule_count == 0u) { return; }
        auto* pointer{tagged_pointer(granule_begin, tag)};
        auto const emit_one{[](::std::byte* ptr) noexcept
        {
            if constexpr(ZeroData)
            { asm volatile(".arch_extension memtag\nstzg %0, [%0]" :: "r"(ptr) : "memory"); }
            else
            { asm volatile(".arch_extension memtag\nstg %0, [%0]" :: "r"(ptr) : "memory"); }
        }};
        auto const emit_two{[](::std::byte* ptr) noexcept
        {
            if constexpr(ZeroData)
            { asm volatile(".arch_extension memtag\nstz2g %0, [%0]" :: "r"(ptr) : "memory"); }
            else
            { asm volatile(".arch_extension memtag\nst2g %0, [%0]" :: "r"(ptr) : "memory"); }
        }};
        auto const emit_block{[](::std::byte* ptr) noexcept
        {
            if constexpr(ZeroData)
            { asm volatile(".arch_extension memtag\ndc gzva, %0" :: "r"(ptr) : "memory"); }
            else
            { asm volatile(".arch_extension memtag\ndc gva, %0" :: "r"(ptr) : "memory"); }
        }};
        if(granule_count == 1u) [[likely]] { emit_one(pointer); return; }
        if(granule_count == 2u) [[likely]] { emit_two(pointer); return; }
        if(granule_count == 3u) { emit_two(pointer); emit_one(pointer + 32u); return; }
        if(granule_count == 4u) { emit_two(pointer); emit_two(pointer + 32u); return; }
        ::std::size_t rem_bytes{granule_count * 16uz};
        auto const blk{static_cast<::std::size_t>(dczid_block_bytes())};
        if(blk >= 64uz && (blk & (blk - 1uz)) == 0uz && rem_bytes >= blk)
        {
            auto const misalign{reinterpret_cast<::std::uintptr_t>(pointer) & (blk - 1uz)};
            auto const head{misalign ? (blk - misalign) : 0uz};
            if(head <= rem_bytes && rem_bytes - head >= blk)
            {
                ::std::size_t align_rem{head};
                while(align_rem >= 32uz) { emit_two(pointer); pointer += 32uz; align_rem -= 32uz; rem_bytes -= 32uz; }
                if(align_rem >= 16uz) { emit_one(pointer); pointer += 16uz; rem_bytes -= 16uz; }
                do
                {
                    emit_block(pointer);
                    pointer += blk;
                    rem_bytes -= blk;
                }
                while(rem_bytes >= blk);
            }
        }
        while(rem_bytes >= 32uz) { emit_two(pointer); pointer += 32uz; rem_bytes -= 32uz; }
        if(rem_bytes != 0uz) { emit_one(pointer); }
#else
        static_cast<void>(granule_begin); static_cast<void>(granule_count); static_cast<void>(tag);
#endif
    }
    [[nodiscard]] inline ::std::uint8_t load_tag(::std::byte* granule) noexcept
    {
#if defined(__linux__) && defined(__aarch64__)
        ::std::uintptr_t result{};
        asm volatile(".arch_extension memtag\nldg %0, [%1]" : "=r"(result) : "r"(granule) : "memory");
        return static_cast<::std::uint8_t>((result >> arm_mte_layout.host_start) & 15u);
#else
        static_cast<void>(granule); return 0u;
#endif
    }
    inline void finish_tag_writes() noexcept
    {
#if defined(__linux__) && defined(__aarch64__)
        // Publish allocation tags before subsequent data operations or an
        // allocator's synchronization publishes the newly tagged allocation.
        asm volatile("dmb ish" ::: "memory");
#endif
    }
    [[nodiscard]] constexpr int protection_for(bool active) noexcept
    {
#if defined(__linux__) && defined(__aarch64__)
        return active ? protection_flag : 0;
#else
        static_cast<void>(active); return 0;
#endif
    }
}
