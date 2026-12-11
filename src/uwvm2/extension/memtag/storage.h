/*************************************************************
 * UlteSoft WebAssembly Virtual Machine (Version 2)          *
 * Copyright (c) 2025-present UlteSoft. All rights reserved. *
 * Licensed under the APL-2.0 License (see LICENSE file).    *
 *************************************************************/
#pragma once
#include <uwvm2/utils/allocator/sanitizer_mapping.h>
#include <uwvm2/utils/allocator/resource_limit.h>
#ifndef UWVM_MODULE
# include <uwvm2/utils/macro/push_macros.h>
# include <atomic>
# include <cstddef>
# include <cstdint>
# include <cstdlib>
# include <cstring>
# include <limits>
# include <memory>
# include <new>
# include <optional>
# include <utility>
# include <fast_io.h>
# include <uwvm2/object/memory/platform_page/impl.h>
# include <uwvm2/extension/adm/types.h>
# include <uwvm2/utils/mutex/rw_spin_lock.h>
# include "instruction.h"
# include "shadow.h"
# include "managed_allocations.h"
# if defined(UWVM_SUPPORT_MMAP) && !(defined(_WIN32) || defined(__CYGWIN__))
#  include <sys/mman.h>
# endif
#endif
#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif

namespace uwvm2::runtime::lib { extern "C++" { class ThreadedLlvmChild; } }
UWVM_MODULE_EXPORT namespace uwvm2::extension::memtag
{
    enum class storage_error : unsigned
    {
        none, already_enabled, invalid_configuration, address_not_representable,
        capacity_exceeded, allocation_failed, unsupported_backend
    };
    enum class storage_backend : unsigned { disabled, growable, reserved };
    enum class storage_operation : unsigned { allocate, reserve, commit };
#if defined(UWVM_TEST)
    namespace details
    {
        // Test-only deterministic failure before any allocation/commit mutation.
        inline bool (*storage_failure_test_hook)(storage_operation, ::std::size_t){};
    }
#endif

    // One shadow belongs to one native linear-memory backing, not to an import
    // or module index. Defined-memory aliases borrow this same owner.
    // Default construction allocates nothing. Configuration/reset/move require
    // quiescence; allocator growth requires the owner's existing relocation pin.
    class shadow_storage
    {
        // The threaded compiler uses the offsets of the reader gate and prepared
        // length to emit a complete owner-bound scalar operation.
        friend class ::uwvm2::runtime::lib::ThreadedLlvmChild;
        mutable managed_allocations allocations_{};
        void* data_{};
        ::std::size_t allocated_bytes_{};
        ::std::size_t committed_bytes_{};
        ::std::uint64_t maximum_memory_bytes_{};
        ::std::atomic_size_t prepared_memory_bytes_{};
        ::std::size_t page_size_{};
        address_width width_{address_width::i32};
        ::std::uint8_t ignored_bits_{};
        ::std::uint8_t tag_start_{28u};
        ::std::uint64_t address_mask_{UINT32_MAX};
        storage_backend backend_{};
        bool shared_{};
        // Allocated only for enabled shared owners. All aliases borrow this same
        // control; no module index or raw byte address identifies a tag lease.
        ::uwvm2::utils::mutex::rwlock_t* shared_tag_gate_{};
        ::uwvm2::utils::allocator::resource::reservation<::uwvm2::utils::allocator::resource::pool::memtag> allocation_charge_{};
#if defined(__linux__) && defined(__aarch64__)
        bool hardware_selected_{};
        ::std::byte* hardware_base_{};
#endif

        [[nodiscard]] static constexpr ::std::size_t tags_for(::std::size_t bytes) noexcept
        { return bytes / 16u + static_cast<::std::size_t>(bytes % 16u != 0u); }
        [[nodiscard]] constexpr ::std::size_t tag_stride() const noexcept
        { return shared_ ? sizeof(::std::atomic<::std::uint8_t>) : sizeof(::std::uint8_t); }
        [[nodiscard]] static bool should_fail(storage_operation operation, ::std::size_t bytes) noexcept
        {
#if defined(UWVM_TEST)
            return details::storage_failure_test_hook != nullptr && details::storage_failure_test_hook(operation, bytes);
#else
            static_cast<void>(operation); static_cast<void>(bytes); return false;
#endif
        }
        [[nodiscard]] static void* reserve(::std::size_t bytes) noexcept
        {
            if(should_fail(storage_operation::reserve, bytes)) { return nullptr; }
#if defined(UWVM_SUPPORT_MMAP) && (defined(_WIN32) || defined(__CYGWIN__))
# if !defined(__CYGWIN__) && !defined(__WINE__) && !defined(__BIONIC__) && defined(_WIN32_WINDOWS)
            return ::fast_io::win32::VirtualAlloc(nullptr, bytes, 0x00002000u, 0x01u);
# else
            void* address{};
            auto length{bytes};
            auto const error{::fast_io::win32::nt::nt_allocate_virtual_memory<false>(
                reinterpret_cast<void*>(-1), ::std::addressof(address), 0u, ::std::addressof(length), 0x00002000u, 0x01u)};
            return error ? nullptr : address;
# endif
#elif defined(UWVM_SUPPORT_MMAP)
#if defined(__linux__)
            auto const address{::uwvm2::utils::allocator::sanitizer_mapping::reserve(bytes,MAP_PRIVATE|MAP_ANONYMOUS)};
#else
            auto const address{::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)};
#endif
            return address == MAP_FAILED ? nullptr : address;
#else
            static_cast<void>(bytes); return nullptr;
#endif
        }
        [[nodiscard]] bool commit(::std::size_t new_bytes) noexcept
        {
            if(new_bytes <= committed_bytes_) { return true; }
            if(should_fail(storage_operation::commit, new_bytes - committed_bytes_)) { return false; }
            auto const control_bytes{shared_tag_gate_ == nullptr ? 0uz : sizeof(*shared_tag_gate_)};
            if(new_bytes > SIZE_MAX-control_bytes) { return false; }
            ::uwvm2::utils::allocator::resource::resize_transaction<::uwvm2::utils::allocator::resource::pool::memtag>
                charge{allocation_charge_,new_bytes+control_bytes};
            if(!charge) { return false; }
#if defined(UWVM_SUPPORT_MMAP) && (defined(_WIN32) || defined(__CYGWIN__))
# if !defined(__CYGWIN__) && !defined(__WINE__) && !defined(__BIONIC__) && defined(_WIN32_WINDOWS)
            auto const address{::fast_io::win32::VirtualAlloc(data_, new_bytes, 0x00001000u, 0x04u)};
            if(address != data_) { return false; }
# else
            void* address{data_};
            auto length{new_bytes};
            auto const error{::fast_io::win32::nt::nt_allocate_virtual_memory<false>(
                reinterpret_cast<void*>(-1), ::std::addressof(address), 0u, ::std::addressof(length), 0x00001000u, 0x04u)};
            if(error || address != data_) { return false; }
# endif
#elif defined(UWVM_SUPPORT_MMAP)
            if(::mprotect(static_cast<::std::byte*>(data_) + committed_bytes_,
                          new_bytes - committed_bytes_, PROT_READ | PROT_WRITE) != 0) { return false; }
#else
            static_cast<void>(new_bytes); return false;
#endif
#if defined(__linux__)
            ::uwvm2::utils::allocator::sanitizer_mapping::accessible(static_cast<::std::byte*>(data_)+committed_bytes_,new_bytes-committed_bytes_);
#endif
            charge.commit();
            committed_bytes_ = new_bytes;
            return true;
        }
        constexpr void release_allocation() noexcept
        {
            if(data_ == nullptr) { return; }
            if(backend_ == storage_backend::growable) { ::uwvm2::utils::allocator::fast_io_strict::native_strict_global_allocator::deallocate(data_); }
            else
            {
#if defined(UWVM_SUPPORT_MMAP) && (defined(_WIN32) || defined(__CYGWIN__))
# if !defined(__CYGWIN__) && !defined(__WINE__) && !defined(__BIONIC__) && defined(_WIN32_WINDOWS)
                static_cast<void>(::fast_io::win32::VirtualFree(data_, 0u, 0x00008000u));
# else
                void* address{data_};
                ::std::size_t length{};
                static_cast<void>(::fast_io::win32::nt::nt_free_virtual_memory<false>(
                    reinterpret_cast<void*>(-1), ::std::addressof(address), ::std::addressof(length), 0x00008000u));
# endif
#elif defined(UWVM_SUPPORT_MMAP)
#if defined(__linux__)
                static_cast<void>(::uwvm2::utils::allocator::sanitizer_mapping::release(data_,allocated_bytes_));
#else
                static_cast<void>(::munmap(data_, allocated_bytes_));
#endif
#endif
            }
        }
        void initialize_tags(void* storage, ::std::size_t first, ::std::size_t end) const noexcept
        {
            if(first == end) { return; }
            if(shared_)
            {
                auto* const tags{static_cast<::std::atomic<::std::uint8_t>*>(storage)};
                for(auto index{first}; index != end; ++index)
                { ::std::construct_at(tags + index, ::std::uint8_t{}); }
            }
            else
            {
                // Start lifetime without writing the reserved anonymous pages.
                // Growable allocations do need explicit zero initialization.
                auto* const tags{static_cast<::std::uint8_t*>(storage)};
                ::new(static_cast<void*>(tags + first)) ::std::uint8_t[end - first];
                if(backend_ == storage_backend::growable) { ::std::memset(tags + first, 0, end - first); }
            }
        }
        void copy_tags(void* replacement, ::std::size_t count) const noexcept
        {
            if(count == 0u) { return; }
            if(shared_)
            {
                auto* const destination{static_cast<::std::atomic<::std::uint8_t>*>(replacement)};
                auto* const source{static_cast<::std::atomic<::std::uint8_t>*>(data_)};
                for(::std::size_t index{}; index != count; ++index)
                { ::std::construct_at(destination + index, source[index].load(::std::memory_order_relaxed)); }
            }
            else { ::std::memcpy(replacement, data_, count); }
        }
        constexpr void take(shadow_storage& other) noexcept
        {
            allocations_.take(other.allocations_);
            data_ = ::std::exchange(other.data_, nullptr);
            allocation_charge_ = ::std::move(other.allocation_charge_);
            shared_tag_gate_ = ::std::exchange(other.shared_tag_gate_, nullptr);
            allocated_bytes_ = ::std::exchange(other.allocated_bytes_, 0u);
            committed_bytes_ = ::std::exchange(other.committed_bytes_, 0u);
            maximum_memory_bytes_ = ::std::exchange(other.maximum_memory_bytes_, 0u);
            prepared_memory_bytes_.store(other.prepared_memory_bytes_.load(::std::memory_order_relaxed), ::std::memory_order_relaxed);
            other.prepared_memory_bytes_.store(0u, ::std::memory_order_relaxed);
            page_size_ = ::std::exchange(other.page_size_, 0u);
            width_ = ::std::exchange(other.width_, address_width::i32);
            address_mask_ = ::std::exchange(other.address_mask_, UINT32_MAX);
            ignored_bits_ = ::std::exchange(other.ignored_bits_, 0u);
            tag_start_ = ::std::exchange(other.tag_start_, 28u);
            backend_ = ::std::exchange(other.backend_, storage_backend::disabled);
            shared_ = ::std::exchange(other.shared_, false);
#if defined(__linux__) && defined(__aarch64__)
            hardware_base_ = ::std::exchange(other.hardware_base_, nullptr);
            hardware_selected_ = ::std::exchange(other.hardware_selected_, false);
#endif
        }

    public:
        constexpr shadow_storage() noexcept = default;
        shadow_storage(shadow_storage const&) = delete;
        shadow_storage& operator=(shadow_storage const&) = delete;
        constexpr shadow_storage(shadow_storage&& other) noexcept { take(other); }
        constexpr shadow_storage& operator=(shadow_storage&& other) noexcept
        {
            if(this != ::std::addressof(other)) { reset(); take(other); }
            return *this;
        }
        constexpr ~shadow_storage() { reset(); }

        [[nodiscard]] constexpr bool enabled() const noexcept { return backend_ != storage_backend::disabled; }
        [[nodiscard]] constexpr address_width width() const noexcept { return width_; }
        [[nodiscard]] constexpr unsigned ignored_bits() const noexcept { return ignored_bits_; }
        [[nodiscard]] constexpr ::std::uint64_t address_mask() const noexcept { return address_mask_; }
        [[nodiscard]] constexpr ::std::uint64_t canonical_address(::std::uint64_t raw) const noexcept
        { return ignored_bits_ ? raw & address_mask() : raw; }
        [[nodiscard]] constexpr owner_backend resolved_backend() const noexcept
        { return hardware_selected() ? owner_backend::arm_mte : owner_backend::software; }
        [[nodiscard]] constexpr unsigned tag_start_bit() const noexcept { return tag_start_; }
        [[nodiscard]] constexpr tag_geometry geometry() const noexcept
        { return make_tag_geometry(width_,ignored_bits_,tag_start_bit()); }

        // An ADM-only memory needs no allocation tags or native tag lease.
        [[nodiscard]] constexpr storage_error configure_adm(address_width width, bool shared, unsigned ignored_bits) noexcept
        {
            if(enabled()) { return storage_error::already_enabled; }
            if((width != address_width::i32 && width != address_width::i64) || ignored_bits >= static_cast<unsigned>(width))
            { return storage_error::invalid_configuration; }
            width_ = width;
            tag_start_ = static_cast<::std::uint8_t>(static_cast<unsigned>(width) - 4u);
            address_mask_ = adm_address_mask(width,ignored_bits);
            shared_ = shared;
            ignored_bits_ = static_cast<::std::uint8_t>(ignored_bits);
            maximum_memory_bytes_ = ignored_bits ? address_mask()+1u : UINT64_MAX;
            return storage_error::none;
        }
        // Access requires the same read/write lease used for shadow tags.
        [[nodiscard]] managed_allocations& allocation_directory() const noexcept { return allocations_; }
        [[nodiscard]] constexpr bool shared() const noexcept { return shared_; }
        [[nodiscard]] constexpr bool shared_tag_lease_ready() const noexcept
        { return !enabled() || !shared_ || shared_tag_gate_ != nullptr; }

        // Stable for the lifetime of this published native owner. The JIT
        // uses the same fair reader protocol as with_shared_tag_lease.
        [[nodiscard]] constexpr ::std::atomic_uint* shared_tag_lease_word() const noexcept
        { return shared_tag_gate_ == nullptr ? nullptr : ::std::addressof(shared_tag_gate_->bits); }

        [[nodiscard,gnu::always_inline]] constexpr ::uwvm2::utils::mutex::rwlock_t* shared_tag_gate() const noexcept
        { return shared_tag_gate_; }

        // The caller already owns the source and any relocation pin. The entire
        // tag proof and actual byte effect belong inside this short callback.
        // No Guest call, debugger pause, blocking Host I/O, trap or longjmp may
        // occur here. In particular, data WRITES are readers of allocation tags.
        template<bool Shared, bool Exclusive = false, typename Function>
        inline decltype(auto) with_shared_tag_lease(Function&& function) const noexcept
        {
            static_assert(noexcept(::std::forward<Function>(function)()));
            if constexpr(Shared)
            {
                if(shared_tag_gate_ != nullptr)
                {
                    if constexpr(Exclusive)
                    {
                        shared_tag_exclusive_guard held{*shared_tag_gate_};
                        return ::std::forward<Function>(function)();
                    }
                    else
                    {
                        ::uwvm2::utils::mutex::rw_fair_shared_guard_t held{*shared_tag_gate_};
                        return ::std::forward<Function>(function)();
                    }
                }
            }
            // Shared=false has no gate test, lock acquisition or allocation.
            return ::std::forward<Function>(function)();
        }
#if defined(UWVM_TEST)
        [[nodiscard]] unsigned shared_tag_state_for_test() const noexcept
        { return shared_tag_gate_ == nullptr ? 0u : shared_tag_gate_->bits.load(::std::memory_order_acquire); }
        [[nodiscard]] constexpr void const* shared_tag_identity_for_test() const noexcept
        { return shared_tag_gate_; }
#endif
        [[nodiscard]] constexpr bool stable_address() const noexcept { return backend_ == storage_backend::reserved; }
        // The reserved software shadow can pack neighboring tags into one
        // unaligned read. Keep one readable byte beyond the prepared prefix.
        [[nodiscard]] constexpr bool has_private_tag_lookahead() const noexcept
        {
#if defined(__linux__) && defined(__x86_64__)
            return stable_address() && !shared_ && maximum_memory_bytes_ != 0u;
#else
            return false;
#endif
        }
        [[nodiscard]] constexpr ::std::uint64_t maximum_memory_bytes() const noexcept { return maximum_memory_bytes_; }
        [[nodiscard]] constexpr void* tag_data() const noexcept { return data_; }
        // Immutable cold plan, selected while configuring the unpublished owner.
        // Full CLI translation precedes deferred active-data initialization; JIT
        // and cache identity must not use the later activation state as policy.
        [[nodiscard]] constexpr bool hardware_selected() const noexcept
        {
#if defined(__linux__) && defined(__aarch64__)
            return hardware_selected_;
#else
            return false;
#endif
        }
        [[nodiscard]] constexpr bool hardware_active() const noexcept
        {
#if defined(__linux__) && defined(__aarch64__)
            return hardware_base_ != nullptr;
#else
            return false;
#endif
        }
        [[nodiscard]] constexpr ::std::byte* hardware_base() const noexcept
        {
#if defined(__linux__) && defined(__aarch64__)
            return hardware_base_;
#else
            return nullptr;
#endif
        }

        // Quiescent activation follows data/global initialization and precedes
        // guest publication. No allocation, tag write or mode change occurs on
        // unsupported hosts. Non-mmap owners deliberately remain software-only.
        [[nodiscard]] hardware_mte::setup_result activate_hardware(
            ::std::byte* base, ::std::size_t current_bytes) noexcept
        {
#if defined(__linux__) && defined(__aarch64__)
            using error = hardware_mte::setup_error;
            if(!enabled() || !stable_address() || base == nullptr || current_bytes > prepared_memory_bytes())
            { return {error::invalid_configuration}; }
            if(!hardware_selected_) { return {error::unsupported}; }
            if(hardware_base_ != nullptr)
            { return hardware_base_ == base ? hardware_mte::setup_result{} : hardware_mte::setup_result{error::invalid_configuration}; }
            auto const mode{hardware_mte::enable_current_thread_selected()};
            if(!mode) { return mode; }
            auto const mapping{hardware_mte::protect_mapping(base, current_bytes, page_size_)};
            if(!mapping) { return mapping; }
            auto const count{tags_for(current_bytes)};
            ::std::size_t index{};
            while(index != count)
            {
                auto const tag{shared_ ? static_cast<::std::atomic<::std::uint8_t>*>(data_)[index].load(::std::memory_order_relaxed)
                                       : static_cast<::std::uint8_t*>(data_)[index]};
                auto const masked{static_cast<::std::uint8_t>(tag & 15u)};
                if(masked == 0u) { ++index; continue; }
                ::std::size_t run_end{index + 1u};
                while(run_end != count)
                {
                    auto const next_tag{shared_ ? static_cast<::std::atomic<::std::uint8_t>*>(data_)[run_end].load(::std::memory_order_relaxed)
                                                : static_cast<::std::uint8_t*>(data_)[run_end]};
                    if((next_tag & 15u) != masked) { break; }
                    ++run_end;
                }
                hardware_mte::store_tags_span<false>(base + index * 16u, run_end - index, masked);
                index = run_end;
            }
            hardware_mte::finish_tag_writes();
            hardware_base_ = base;
            return {};
#else
            static_cast<void>(base); static_cast<void>(current_bytes);
            return {hardware_mte::setup_error::unsupported};
#endif
        }
        [[nodiscard]] ::std::size_t prepared_memory_bytes() const noexcept
        { return prepared_memory_bytes_.load(::std::memory_order_acquire); }
        [[nodiscard]] ::std::size_t tag_count() const noexcept { return tags_for(prepared_memory_bytes()); }

    private:
        template<::std::unsigned_integral Address, bool Shared>
        [[nodiscard]] constexpr bool configured_for_view() const noexcept
        {
            constexpr auto expected{sizeof(Address) == 4u ? address_width::i32 : address_width::i64};
            return enabled() && width_ == expected && shared_ == Shared;
        }

        template<::std::unsigned_integral Address, bool Shared>
        [[nodiscard]] shadow_view<Address,Shared> prepared_view(::std::uint64_t memory_bytes,
            ::uwvm2::utils::mutex::rwlock_t* write_gate) const noexcept
        {
            using view_type = shadow_view<Address,Shared>;
            if(memory_bytes > prepared_memory_bytes()) { return {nullptr,0u,view_type::address_capacity+1u}; }
            return {static_cast<typename view_type::tag_type*>(data_),tags_for(static_cast<::std::size_t>(memory_bytes)),
                    memory_bytes,hardware_base(),write_gate,static_cast<Address>(address_mask()),tag_start_bit()};
        }

    public:
        // Configuration is immutable for the executing owner's lifetime. The
        // factory retains only the owner. Each call under a fresh relocation
        // pin acquires the current prepared length and borrows the current tags.
        template<::std::unsigned_integral Address>
        [[nodiscard]] auto private_view_factory() const & noexcept
        {
            auto borrow{[this](::std::uint64_t bytes) noexcept { return prepared_view<Address,false>(bytes,nullptr); }};
            using factory = ::std::optional<decltype(borrow)>;
            return configured_for_view<Address,false>() ? factory{borrow} : factory{};
        }
        template<::std::unsigned_integral Address>
        auto private_view_factory() const && = delete;

        // Returns a bounded borrowed snapshot. For growable storage the caller
        // must hold the native owner's memory-operation guard for its lifetime.
        // The memory length must come from that owner, never an imported alias's
        // independent counter. mmap callers load its published length acquire.
        template<::std::unsigned_integral Address, bool Shared = false>
        [[nodiscard]] shadow_view<Address, Shared> view(::std::uint64_t memory_bytes) const noexcept
        {
            if(!enabled() && ignored_bits_ && static_cast<unsigned>(width_) == sizeof(Address)*8u && shared_ == Shared)
            { return {nullptr,0u,memory_bytes,nullptr,nullptr,static_cast<Address>(address_mask()),tag_start_bit(),false}; }
            if(!configured_for_view<Address,Shared>()) { return {nullptr,0u,shadow_view<Address,Shared>::address_capacity+1u}; }
            return prepared_view<Address,Shared>(memory_bytes,shared_tag_gate_);
        }

        // Internal complete-operation path: the caller holds this exact
        // owner's tag lease. Tag-mutating operations hold it EXCLUSIVELY across
        // both tag publication and any zeroing effect. Avoid recursive locking;
        // ordinary borrowed views must keep their automatic write gate.
        template<::std::unsigned_integral Address, bool Shared = false>
        [[nodiscard]] shadow_view<Address, Shared> view_under_tag_lease(::std::uint64_t memory_bytes) const noexcept
        {
            if(!enabled()) { return view<Address,Shared>(memory_bytes); }
            if(!configured_for_view<Address,Shared>()) { return {nullptr,0u,shadow_view<Address,Shared>::address_capacity+1u}; }
            return prepared_view<Address,Shared>(memory_bytes,nullptr);
        }

        // Call after native memory initialization and before guest publication.
        // Failed configuration leaves the storage disabled and unallocated.
        [[nodiscard]] storage_error enable(address_width width, bool shared, storage_backend backend,
                                             ::std::uint64_t current_bytes, ::std::uint64_t maximum_bytes,
                                             unsigned ignored_bits = 4u, owner_backend requested = default_owner_backend,
                                             ::std::optional<unsigned> saved_tag_start = {}) noexcept
        {
            if(enabled()) { return storage_error::already_enabled; }
            bool const address64{width == address_width::i64};
            unsigned const software_start{static_cast<unsigned>(width) - 4u};
            if((width != address_width::i32 && !address64) ||
               !::uwvm2::extension::adm::valid_tag_field(address64, ignored_bits, saved_tag_start.value_or(software_start)) ||
               (backend != storage_backend::growable && backend != storage_backend::reserved))
            { return storage_error::invalid_configuration; }
            auto const encoding_capacity{adm_address_mask(width,ignored_bits)+1u};
            if(current_bytes > encoding_capacity || current_bytes > ::std::numeric_limits<::std::size_t>::max())
            { return storage_error::address_not_representable; }
            auto const growth_limit{width == address_width::i64 && encoding_capacity > (UINT64_C(1) << 48u) ?
                UINT64_C(1) << 48u : encoding_capacity};
            if(maximum_bytes > growth_limit) { maximum_bytes = growth_limit; }
            if(maximum_bytes > ::std::numeric_limits<::std::size_t>::max())
            { maximum_bytes = ::std::numeric_limits<::std::size_t>::max(); }
            if(current_bytes > maximum_bytes) { return storage_error::capacity_exceeded; }
            shadow_storage candidate;
            candidate.width_ = width;
            candidate.address_mask_ = adm_address_mask(width,ignored_bits);
            candidate.ignored_bits_ = static_cast<::std::uint8_t>(ignored_bits);
            candidate.shared_ = shared;
            candidate.backend_ = backend;
            candidate.maximum_memory_bytes_ = maximum_bytes;
            if(requested == owner_backend::x86_mtt) { return storage_error::unsupported_backend; }
            // A restored pointer keeps its saved field. Native checked accesses
            // can move any already-validated four-bit field to the host position.
#if defined(__linux__) && defined(__aarch64__)
            candidate.hardware_selected_ = hardware_mte::can_select_hardware_backend(
                hardware_mte::query_capabilities(), requested,
                backend == storage_backend::reserved, logging_requested(), store_only_requested());
#endif
            if(requested == owner_backend::arm_mte && !candidate.hardware_selected()) { return storage_error::unsupported_backend; }
            candidate.tag_start_ = static_cast<::std::uint8_t>(saved_tag_start.value_or(
                candidate.hardware_selected() ? arm_mte_layout.guest_start(width,ignored_bits) : software_start));
            if(backend == storage_backend::reserved)
            {
#if !defined(UWVM_SUPPORT_MMAP)
                return storage_error::unsupported_backend;
#else
                auto const [page_size, success]{::uwvm2::object::memory::platform_page::get_platform_page_size()};
                if(!success || page_size == 0u || (page_size & (page_size - 1u)) != 0u)
                { return storage_error::invalid_configuration; }
                candidate.page_size_ = page_size;
                auto const count{tags_for(static_cast<::std::size_t>(maximum_bytes))};
                auto const stride{candidate.tag_stride()};
                auto const lookahead{static_cast<::std::size_t>(candidate.has_private_tag_lookahead())};
                if(count > (::std::numeric_limits<::std::size_t>::max() - (page_size - 1u) - lookahead) / stride)
                { return storage_error::address_not_representable; }
                auto const raw_bytes{count * stride + lookahead};
                auto const allocation_bytes{(raw_bytes + page_size - 1u) & ~(page_size - 1u)};
                if(allocation_bytes != 0u)
                {
                    candidate.data_ = reserve(allocation_bytes);
                    if(candidate.data_ == nullptr) { return storage_error::allocation_failed; }
                    candidate.allocated_bytes_ = allocation_bytes;
                }
#endif
            }
            auto const error{candidate.prepare_growth(current_bytes)};
            if(error != storage_error::none) { return error; }
            if(shared)
            {
                using control_type = ::uwvm2::utils::mutex::rwlock_t;
                static_assert(alignof(control_type) <= alignof(::std::max_align_t));
                if(should_fail(storage_operation::allocate, sizeof(control_type)))
                { return storage_error::allocation_failed; }
                auto const charged{candidate.allocation_charge_.bytes()};
                if(charged > SIZE_MAX-sizeof(control_type) || !candidate.allocation_charge_.resize(charged+sizeof(control_type)))
                { return storage_error::capacity_exceeded; }
                candidate.shared_tag_gate_ = static_cast<control_type*>(::uwvm2::utils::allocator::fast_io_strict::native_strict_global_allocator::allocate(sizeof(control_type)));
                if(candidate.shared_tag_gate_ == nullptr) { return storage_error::allocation_failed; }
                ::std::construct_at(candidate.shared_tag_gate_);
            }
            if(candidate.hardware_selected()) { note_selected_hardware_backend(); }
            *this = ::std::move(candidate);
            return storage_error::none;
        }

        // Must run under the native owner's grow lock, before data relocation/
        // commitment and before publishing its new logical byte length.
        // A later native allocation failure may retain prepared capacity; this
        // never publishes memory and preserves every previously accessible tag.
        [[nodiscard]] storage_error prepare_growth(::std::uint64_t new_memory_bytes) noexcept
        {
            if(!enabled())
            {
                if(ignored_bits_ && new_memory_bytes && new_memory_bytes-1u > address_mask()) { return storage_error::capacity_exceeded; }
                return storage_error::none;
            }
            if(new_memory_bytes > maximum_memory_bytes_) { return storage_error::capacity_exceeded; }
            if(new_memory_bytes > ::std::numeric_limits<::std::size_t>::max())
            { return storage_error::address_not_representable; }
            auto const old_bytes{prepared_memory_bytes_.load(::std::memory_order_relaxed)};
            if(new_memory_bytes <= old_bytes) { return storage_error::none; }
            auto const previous{tags_for(old_bytes)};
            auto const needed{tags_for(static_cast<::std::size_t>(new_memory_bytes))};
            auto const stride{tag_stride()};
            if(needed > ::std::numeric_limits<::std::size_t>::max() / stride)
            { return storage_error::address_not_representable; }
            auto const bytes{needed * stride};
            if(backend_ == storage_backend::reserved)
            {
                auto const lookahead{static_cast<::std::size_t>(has_private_tag_lookahead())};
                if(bytes > ::std::numeric_limits<::std::size_t>::max() - (page_size_ - 1u) - lookahead)
                { return storage_error::address_not_representable; }
                auto const rounded{(bytes + lookahead + page_size_ - 1u) & ~(page_size_ - 1u)};
                if(rounded > allocated_bytes_) { return storage_error::capacity_exceeded; }
                if(!commit(rounded)) { return storage_error::allocation_failed; }
                initialize_tags(data_, previous, needed);
            }
            else if(bytes > allocated_bytes_)
            {
                if(should_fail(storage_operation::allocate, bytes)) { return storage_error::allocation_failed; }
                auto const control_bytes{shared_tag_gate_ == nullptr ? 0uz : sizeof(*shared_tag_gate_)};
                if(bytes > SIZE_MAX-control_bytes) { return storage_error::capacity_exceeded; }
                // Old and replacement allocations coexist during copying.
                ::uwvm2::utils::allocator::resource::reservation<::uwvm2::utils::allocator::resource::pool::memtag> replacement_charge;
                if(!replacement_charge.resize(bytes+control_bytes)) { return storage_error::capacity_exceeded; }
                auto* const replacement{::uwvm2::utils::allocator::fast_io_strict::native_strict_global_allocator::allocate(bytes)};
                if(replacement == nullptr) { return storage_error::allocation_failed; }
                copy_tags(replacement, previous);
                initialize_tags(replacement, previous, needed);
                ::uwvm2::utils::allocator::fast_io_strict::native_strict_global_allocator::deallocate(data_);
                data_ = replacement;
                allocated_bytes_ = bytes;
                allocation_charge_ = ::std::move(replacement_charge);
            }
            else { initialize_tags(data_, previous, needed); }
            prepared_memory_bytes_.store(static_cast<::std::size_t>(new_memory_bytes), ::std::memory_order_release);
            return storage_error::none;
        }

        constexpr void reset() noexcept
        {
            allocations_.reset();
            // Configuration/move/reset remain quiescent operations. A tag lease
            // is not source-lifetime authority and cannot authorize retirement.
            if(shared_tag_gate_ != nullptr)
            {
                ::std::destroy_at(shared_tag_gate_);
                ::uwvm2::utils::allocator::fast_io_strict::native_strict_global_allocator::deallocate(shared_tag_gate_);
                shared_tag_gate_ = nullptr;
            }
            release_allocation();
            allocation_charge_.reset();
            data_ = nullptr;
            allocated_bytes_ = committed_bytes_ = page_size_ = 0u;
            maximum_memory_bytes_ = 0u;
            prepared_memory_bytes_.store(0u, ::std::memory_order_relaxed);
            width_ = address_width::i32;
            address_mask_ = UINT32_MAX;
            ignored_bits_ = 0u;
            tag_start_ = 28u;
            backend_ = storage_backend::disabled;
            shared_ = false;
#if defined(__linux__) && defined(__aarch64__)
            hardware_base_ = nullptr;
            hardware_selected_ = false;
#endif
        }
    };
}
#ifndef UWVM_MODULE
# include <uwvm2/utils/macro/pop_macros.h>
#endif
