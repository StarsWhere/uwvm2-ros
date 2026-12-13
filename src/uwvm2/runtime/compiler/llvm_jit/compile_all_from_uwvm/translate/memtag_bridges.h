// Licensed under the APL-2.0 License (see LICENSE file).
// Included inside the JIT details namespace after checked-memory primitives.
// All host owner addresses below are authenticated compiler relocations, never
// guest-provided authority. Native pins end before any diagnostic or unwind.
#include "memtag_shared_lease_ir.h"

template<bool ManagedTraps>
[[noreturn]] inline void llvm_jit_memtag_access_failure(runtime_native_memory_t const& memory,
    ::std::uint64_t raw,::std::uint64_t offset,::std::uint64_t bytes,
    ::uwvm2::extension::memtag::access_result const& failure) noexcept(!ManagedTraps)
{
    namespace mt=::uwvm2::extension::memtag;
    if(failure.error==mt::access_error::tag_mismatch)
    {
        if constexpr(ManagedTraps)
        { ::uwvm2::runtime::lib::llvm_jit_managed_memtag_trap(memory.diagnostic_owner_memory_index,
            raw,failure.mismatch_granule,failure.pointer_tag,failure.allocation_tag); }
        else
        { ::uwvm2::runtime::lib::llvm_jit_memtag_trap(memory.diagnostic_owner_memory_index,
            raw,failure.mismatch_granule,failure.pointer_tag,failure.allocation_tag); }
    }
    else if(failure.error==mt::access_error::out_of_bounds)
    {
        auto const length{::uwvm2::runtime::memtag::details::with_snapshot(memory,
            [](::std::span<::std::byte> data) noexcept { return data.size(); })};
        auto const size{bytes>SIZE_MAX ? SIZE_MAX : static_cast<::std::size_t>(bytes)};
        if constexpr(ManagedTraps)
        { ::uwvm2::runtime::lib::llvm_jit_managed_memory_trap(memory.diagnostic_owner_memory_index,
            offset,failure.address,0u,length,size,0u,0u); }
        else
        { ::uwvm2::runtime::lib::llvm_jit_memory_out_of_bounds_trap(memory.diagnostic_owner_memory_index,
            offset,failure.address,0u,length,size,0u,0u); }
    }
    if constexpr(ManagedTraps)
    { ::uwvm2::runtime::lib::llvm_jit_managed_runtime_trap(
        ::uwvm2::runtime::lib::llvm_jit_trap_kind::runtime_invariant_failure,0u,0u); }
    else
    { ::uwvm2::runtime::lib::llvm_jit_runtime_trap(
        ::uwvm2::runtime::lib::llvm_jit_trap_kind::runtime_invariant_failure,0u,0u); }
    ::fast_io::fast_terminate();
}

template<bool ManagedTraps,typename Address>
[[noreturn,gnu::cold,gnu::noinline]] inline void llvm_jit_memtag_operation_failure(runtime_native_memory_t const& memory,
    ::std::uint64_t first,::std::uint64_t bytes,::uwvm2::extension::memtag::operation_result<Address> const& failure) noexcept(!ManagedTraps)
{
    namespace mt=::uwvm2::extension::memtag;
    if(failure.error==mt::operation_error::memory_access)
    { llvm_jit_memtag_access_failure<ManagedTraps>(memory,first,0u,bytes,failure.access); }
    using trap = ::uwvm2::runtime::lib::llvm_jit_trap_kind;
    auto const kind{mt::is_allocation_rejection(failure.error) ? trap::memtag_allocation_rejected : trap::runtime_invariant_failure};
    if constexpr(ManagedTraps)
    { ::uwvm2::runtime::lib::llvm_jit_managed_runtime_trap(
        kind,0u,0u); }
    else
    { ::uwvm2::runtime::lib::llvm_jit_runtime_trap(
        kind,0u,0u); }
    ::fast_io::fast_terminate();
}

template<::uwvm2::extension::memtag::opcode Operation,typename Address>
[[nodiscard,gnu::noinline]] inline Address llvm_jit_private_allocation_full(runtime_native_memory_t const& memory,
    Address input,Address length) noexcept
{
    auto const result{::uwvm2::runtime::memtag::execute_private_allocation<Operation>(memory,input,length)};
    if(!result) [[unlikely]] { llvm_jit_memtag_operation_failure<false>(memory,input,length,result); }
    return result.value;
}

// Keep the diagnostic result and entropy-retry frame in the full transition.
// Preserve native-width Wasm operands even when the native pointer is 32 bits.
template<::uwvm2::extension::memtag::opcode Operation,typename Address>
[[nodiscard]] inline Address llvm_jit_private_allocation_bridge(::std::uintptr_t owner,Address input,Address length) noexcept
{
    namespace mt=::uwvm2::extension::memtag;
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    static_assert(mt::is_allocation_operation(Operation));
    Address value;
    if(::uwvm2::runtime::memtag::try_short_private_allocation<Operation>(*memory,input,length,value)) { return value; }
    return llvm_jit_private_allocation_full<Operation>(*memory,input,length);
}

// Keep standard host C calling convention so tiny leaf claim/release bridges
// never spill 11–13 registers in prologue/epilogue (unlike PreserveMost).
#if defined(__clang__) && (defined(__x86_64__) || defined(__aarch64__)) && !defined(_WIN32)
# define UWVM_LLVM_JIT_MEMTAG_FAST_CC [[clang::preserve_most]]
inline constexpr ::llvm::CallingConv::ID llvm_jit_memtag_fast_calling_conv{::llvm::CallingConv::PreserveMost};
# define UWVM_LLVM_JIT_MEMTAG_COLD_SLOW_ATTR [[clang::preserve_most]]
#else
# define UWVM_LLVM_JIT_MEMTAG_FAST_CC
inline constexpr ::llvm::CallingConv::ID llvm_jit_memtag_fast_calling_conv{get_llvm_jit_host_calling_conv()};
# define UWVM_LLVM_JIT_MEMTAG_COLD_SLOW_ATTR
#endif

template<::uwvm2::extension::memtag::opcode Operation, bool UseBmi2 = false, unsigned TagStart = 60u>
UWVM_LLVM_JIT_MEMTAG_COLD_SLOW_ATTR [[nodiscard,gnu::noinline,gnu::cold]] inline ::std::uint64_t llvm_jit_adm16_private_allocation_slow(
    runtime_native_memory_t const& memory,::std::uint64_t input,::std::uint64_t length) noexcept
{
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_short_adm16_private_allocation<Operation, runtime_native_memory_t, false, TagStart>(
           memory,input,length,0u,value))
    { return value; }
    if(::uwvm2::runtime::memtag::try_medium_adm16_private_allocation<Operation, runtime_native_memory_t, TagStart>(
           memory,input,length,0u,value))
    { return value; }
    return llvm_jit_private_allocation_full<Operation>(memory,input,length);
}

template<::uwvm2::extension::memtag::opcode Operation, bool UseBmi2 = false, unsigned TagStart = 60u>
UWVM_LLVM_JIT_MEMTAG_COLD_SLOW_ATTR [[nodiscard,gnu::noinline,gnu::cold]] inline ::std::uint64_t llvm_jit_adm16_private_granule_slow(
    runtime_native_memory_t const& memory,::std::uint64_t input) noexcept
{
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_short_adm16_private_one_granule<Operation, runtime_native_memory_t, false, TagStart>(
           memory,input,0u,value))
    { return value; }
    return llvm_jit_private_allocation_full<Operation>(memory,input,::uwvm2::extension::memtag::granule_size);
}

#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::target("bmi2,popcnt"),gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_private_allocation_bridge_bmi2(
    ::std::uintptr_t owner,::std::uint64_t input,::std::uint64_t length,::std::size_t minimum) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_private_allocation_bmi2<Operation>(
           *memory,input,length,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_allocation_slow<Operation, true>(*memory,input,length);
}

template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::target("bmi2,popcnt"),gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_private_granule_bridge_bmi2(
    ::std::uintptr_t owner,::std::uint64_t input,::std::size_t minimum) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_private_one_granule_bmi2<Operation>(
           *memory,input,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_granule_slow<Operation, true>(*memory,input);
}

template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_private_allocation_bridge_generic(
    ::std::uintptr_t owner,::std::uint64_t input,::std::uint64_t length,::std::size_t minimum) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_private_allocation<Operation>(*memory,input,length,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_allocation_slow<Operation>(*memory,input,length);
}

template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_private_granule_bridge_generic(
    ::std::uintptr_t owner,::std::uint64_t input,::std::size_t minimum) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_private_one_granule<Operation>(*memory,input,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_granule_slow<Operation>(*memory,input);
}
#endif

template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard]] inline ::std::uint64_t llvm_jit_adm16_private_allocation_bridge(::std::uintptr_t owner,
    ::std::uint64_t input,::std::uint64_t length,::std::size_t minimum) noexcept
{
#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
    if constexpr(TagStart == 60u &&
                 Operation != ::uwvm2::extension::memtag::opcode::activate &&
                 Operation != ::uwvm2::extension::memtag::opcode::release)
    {
        if(::uwvm2::extension::memtag::software_x86::host_features.bmi2_popcnt) [[likely]]
        {
# if defined(__clang__)
            [[clang::musttail]]
# endif
            return llvm_jit_adm16_private_allocation_bridge_bmi2<Operation>(owner,input,length,minimum);
        }
# if defined(__clang__)
        [[clang::musttail]]
# endif
        return llvm_jit_adm16_private_allocation_bridge_generic<Operation>(owner,input,length,minimum);
    }
#endif
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_private_allocation<Operation, runtime_native_memory_t, TagStart>(
           *memory,input,length,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_allocation_slow<Operation, false, TagStart>(*memory,input,length);
}

template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard]] inline ::std::uint64_t llvm_jit_adm16_private_granule_bridge(::std::uintptr_t owner,
    ::std::uint64_t input,::std::size_t minimum) noexcept
{
#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
    if constexpr(TagStart == 60u &&
                 Operation != ::uwvm2::extension::memtag::opcode::activate &&
                 Operation != ::uwvm2::extension::memtag::opcode::release)
    {
        if(::uwvm2::extension::memtag::software_x86::host_features.bmi2_popcnt) [[likely]]
        {
# if defined(__clang__)
            [[clang::musttail]]
# endif
            return llvm_jit_adm16_private_granule_bridge_bmi2<Operation>(owner,input,minimum);
        }
# if defined(__clang__)
        [[clang::musttail]]
# endif
        return llvm_jit_adm16_private_granule_bridge_generic<Operation>(owner,input,minimum);
    }
#endif
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_private_one_granule<Operation, runtime_native_memory_t, TagStart>(
           *memory,input,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_granule_slow<Operation, false, TagStart>(*memory,input);
}

#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
template<::uwvm2::extension::memtag::opcode Operation, bool UseBmi2 = false, unsigned TagStart = 60u>
UWVM_LLVM_JIT_MEMTAG_COLD_SLOW_ATTR [[nodiscard,gnu::noinline,gnu::cold]] inline ::std::uint64_t llvm_jit_adm16_private_allocation_ros_slow(
    ::std::uintptr_t token,runtime_native_memory_t const& memory,::std::uint64_t input,::std::uint64_t length) noexcept
{
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_short_adm16_private_allocation<Operation, runtime_native_memory_t, false, TagStart>(memory,input,length,0u,value))
    { return value; }
    if(::uwvm2::runtime::memtag::try_medium_adm16_private_allocation<Operation, runtime_native_memory_t, TagStart>(memory,input,length,0u,value))
    { return value; }
    ::uwvm2::runtime::lib::llvm_jit_publish_ros_provenance(token);
    return llvm_jit_private_allocation_full<Operation>(memory,input,length);
}

template<::uwvm2::extension::memtag::opcode Operation, bool UseBmi2 = false, unsigned TagStart = 60u>
UWVM_LLVM_JIT_MEMTAG_COLD_SLOW_ATTR [[nodiscard,gnu::noinline,gnu::cold]] inline ::std::uint64_t llvm_jit_adm16_private_granule_ros_slow(
    ::std::uintptr_t token,runtime_native_memory_t const& memory,::std::uint64_t input) noexcept
{
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_short_adm16_private_one_granule<Operation, runtime_native_memory_t, false, TagStart>(memory,input,0u,value))
    { return value; }
    ::uwvm2::runtime::lib::llvm_jit_publish_ros_provenance(token);
    return llvm_jit_private_allocation_full<Operation>(memory,input,::uwvm2::extension::memtag::granule_size);
}

#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::target("bmi2,popcnt"),gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_private_allocation_ros_bridge_bmi2(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input,::std::uint64_t length,::std::size_t minimum) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_private_allocation_bmi2<Operation>(
           *memory,input,length,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_allocation_ros_slow<Operation, true>(token,*memory,input,length);
}

template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::target("bmi2,popcnt"),gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_private_granule_ros_bridge_bmi2(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input,::std::size_t minimum) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_private_one_granule_bmi2<Operation>(
           *memory,input,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_granule_ros_slow<Operation, true>(token,*memory,input);
}

template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_private_allocation_ros_bridge_generic(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input,::std::uint64_t length,::std::size_t minimum) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_private_allocation<Operation>(*memory,input,length,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_allocation_ros_slow<Operation>(token,*memory,input,length);
}

template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_private_granule_ros_bridge_generic(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input,::std::size_t minimum) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_private_one_granule<Operation>(*memory,input,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_granule_ros_slow<Operation>(token,*memory,input);
}
#endif

// Leaf fast-path ADM16 bridges: try_leaf_adm16_private_* never traps,
// suspends, or invokes callbacks, so defer ROS provenance publication strictly
// to the cold slow path.
template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard]] inline ::std::uint64_t llvm_jit_adm16_private_allocation_ros_bridge(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input,::std::uint64_t length,::std::size_t minimum) noexcept
{
#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
    if constexpr(TagStart == 60u &&
                 Operation != ::uwvm2::extension::memtag::opcode::activate &&
                 Operation != ::uwvm2::extension::memtag::opcode::release)
    {
        if(::uwvm2::extension::memtag::software_x86::host_features.bmi2_popcnt) [[likely]]
        {
# if defined(__clang__)
            [[clang::musttail]]
# endif
            return llvm_jit_adm16_private_allocation_ros_bridge_bmi2<Operation>(token,owner,input,length,minimum);
        }
# if defined(__clang__)
        [[clang::musttail]]
# endif
        return llvm_jit_adm16_private_allocation_ros_bridge_generic<Operation>(token,owner,input,length,minimum);
    }
#endif
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_private_allocation<Operation, runtime_native_memory_t, TagStart>(
           *memory,input,length,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_allocation_ros_slow<Operation, false, TagStart>(token,*memory,input,length);
}

template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard]] inline ::std::uint64_t llvm_jit_adm16_private_granule_ros_bridge(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input,::std::size_t minimum) noexcept
{
#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
    if constexpr(TagStart == 60u &&
                 Operation != ::uwvm2::extension::memtag::opcode::activate &&
                 Operation != ::uwvm2::extension::memtag::opcode::release)
    {
        if(::uwvm2::extension::memtag::software_x86::host_features.bmi2_popcnt) [[likely]]
        {
# if defined(__clang__)
            [[clang::musttail]]
# endif
            return llvm_jit_adm16_private_granule_ros_bridge_bmi2<Operation>(token,owner,input,minimum);
        }
# if defined(__clang__)
        [[clang::musttail]]
# endif
        return llvm_jit_adm16_private_granule_ros_bridge_generic<Operation>(token,owner,input,minimum);
    }
#endif
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_private_one_granule<Operation, runtime_native_memory_t, TagStart>(
           *memory,input,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_granule_ros_slow<Operation, false, TagStart>(token,*memory,input);
}

template<auto Function> struct private_allocation_host_entry;
template<class Result, class... Args, Result(*Function)(Args...) noexcept>
struct private_allocation_host_entry<Function>
{
    static Result invoke(::std::uintptr_t token, Args... arguments) noexcept
    {
        ::uwvm2::runtime::lib::llvm_jit_publish_ros_provenance(token);
        return Function(arguments...);
    }
};
#endif
#undef UWVM_LLVM_JIT_MEMTAG_COLD_SLOW_ATTR

template<auto DirectFunction, auto RosFunction, unsigned TagStart = 60u>
[[nodiscard]] inline ::llvm::Function* resolve_private_adm16_fast_callee(::llvm::IRBuilder<>& b,
    ::llvm::FunctionType* type, ::uwvm2::utils::container::u8string_view name) noexcept
{
    auto mark_input{[&](::llvm::Value* target, unsigned index) noexcept -> ::llvm::Function*
    {
        if(auto* fn=::llvm::dyn_cast_or_null<::llvm::Function>(target))
        {
            constexpr char const* property{TagStart == 60u ? "uwvm.memtag.preserves.low60" : "uwvm.memtag.preserves.tag56"};
            fn->addParamAttr(index,::llvm::Attribute::get(b.getContext(),property));
            fn->addParamAttr(index,::llvm::Attribute::get(b.getContext(),"uwvm.memtag.aligned.on.return"));
            fn->setCallingConv(llvm_jit_memtag_fast_calling_conv);
            fn->setDoesNotThrow();
            fn->getParent()->getOrInsertNamedMetadata(property);
            return fn;
        }
        return nullptr;
    }};
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
    if(auto* token=llvm_jit_ros_provenance(b))
    {
        ::llvm::SmallVector<::llvm::Type*,5> types{token->getType()};
        types.append(type->param_begin(),type->param_end());
        auto* signature=::llvm::FunctionType::get(type->getReturnType(),types,false);
        auto* target=get_llvm_runtime_bridge_function_symbol_value<RosFunction>(b,signature,name);
        return mark_input(target,2u);
    }
#endif
    auto* target=get_llvm_runtime_bridge_function_symbol_value<DirectFunction>(b,type,name);
    return mark_input(target,1u);
}

// Emit a leaf call to a private ADM16 bridge (with cold-path ROS
// provenance publication when ROS is compiled in).
template<auto DirectFunction, auto RosFunction, unsigned TagStart = 60u>
[[nodiscard]] inline ::llvm::Value* emit_private_adm16_fast_call(::llvm::IRBuilder<>& b,
    ::llvm::FunctionType* type, ::uwvm2::utils::container::u8string_view name,
    ::llvm::ArrayRef<::llvm::Value*> arguments) noexcept
{
    auto mark_input{[&](::llvm::Value* target, unsigned index) noexcept
    {
        if(auto* fn=::llvm::dyn_cast_or_null<::llvm::Function>(target))
        {
            constexpr char const* property{TagStart == 60u ? "uwvm.memtag.preserves.low60" : "uwvm.memtag.preserves.tag56"};
            fn->addParamAttr(index,::llvm::Attribute::get(b.getContext(),property));
            fn->addParamAttr(index,::llvm::Attribute::get(b.getContext(),"uwvm.memtag.aligned.on.return"));
            fn->setCallingConv(llvm_jit_memtag_fast_calling_conv);
            fn->setDoesNotThrow();
            fn->getParent()->getOrInsertNamedMetadata(property);
        }
    }};
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
    if(auto* token=llvm_jit_ros_provenance(b))
    {
        ::llvm::SmallVector<::llvm::Type*,5> types{token->getType()};
        types.append(type->param_begin(),type->param_end());
        auto* signature=::llvm::FunctionType::get(type->getReturnType(),types,false);
        auto* target=get_llvm_runtime_bridge_function_symbol_value<RosFunction>(b,signature,name);
        if(!target) { return nullptr; }
        mark_input(target,2u);
        ::llvm::SmallVector<::llvm::Value*,5> values{token};
        values.append(arguments.begin(),arguments.end());
        auto* call=b.CreateCall(signature,target,values);
        call->setDoesNotThrow();
        return apply_llvm_jit_calling_conv(call,llvm_jit_memtag_fast_calling_conv);
    }
#endif
    auto* target=get_llvm_runtime_bridge_function_symbol_value<DirectFunction>(b,type,name);
    if(!target) { return nullptr; }
    mark_input(target,1u);
    auto* call=b.CreateCall(type,target,arguments);
    call->setDoesNotThrow();
    return apply_llvm_jit_calling_conv(call,llvm_jit_memtag_fast_calling_conv);
}

// The private, non-debug allocation bridge has no suspension point between
// publication and the transition. Pass the compiler's token with the operands
// so live Wasm arguments need not spill across a separate publication call.
template<auto Function>
[[nodiscard]] inline ::llvm::Value* emit_private_allocation_call(::llvm::IRBuilder<>& b,
    ::llvm::FunctionType* type, ::uwvm2::utils::container::u8string_view name,
    ::llvm::ArrayRef<::llvm::Value*> arguments, bool adm16_high_tag = false) noexcept
{
    // These direct private ADM16 bridges preserve all but bits [63:60] of
    // the input on every normal return. Record which parameter carries it;
    // the ROS form has an additional provenance argument at the front.
    auto mark_input{[&](::llvm::Value* target, unsigned index) noexcept
    {
        if(!adm16_high_tag) { return; }
        if(auto* fn=::llvm::dyn_cast_or_null<::llvm::Function>(target))
        {
            constexpr char property[]{"uwvm.memtag.preserves.low60"};
            fn->addParamAttr(index,::llvm::Attribute::get(b.getContext(),property));
            fn->addParamAttr(index,::llvm::Attribute::get(b.getContext(),"uwvm.memtag.aligned.on.return"));
            fn->getParent()->getOrInsertNamedMetadata(property);
        }
    }};
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
    if(auto* token=llvm_jit_ros_provenance(b))
    {
        ::llvm::SmallVector<::llvm::Type*,5> types{token->getType()};
        types.append(type->param_begin(),type->param_end());
        auto* signature=::llvm::FunctionType::get(type->getReturnType(),types,false);
        auto* target=get_llvm_runtime_bridge_function_symbol_value<private_allocation_host_entry<Function>::invoke>(
            b,signature,name);
        if(!target) { return nullptr; }
        mark_input(target,2u);
        ::llvm::SmallVector<::llvm::Value*,5> values{token};
        values.append(arguments.begin(),arguments.end());
        return apply_llvm_jit_calling_conv(b.CreateCall(signature,target,values),get_llvm_jit_host_calling_conv());
    }
#endif
    auto* target=get_llvm_runtime_bridge_function_symbol_value<Function>(b,type,name);
    mark_input(target,1u);
    return target ? apply_llvm_jit_host_calling_conv(b.CreateCall(type,target,arguments)) : nullptr;
}

template<::uwvm2::extension::memtag::opcode Operation,typename Address,bool Shared,bool ManagedTraps=false,bool Journal=false>
[[nodiscard]] inline ::std::uint64_t llvm_jit_memtag_operation_bridge(::std::uintptr_t owner,
    ::std::uint64_t first,::std::uint64_t second,::std::uint64_t third,::std::uint64_t fourth) noexcept(!ManagedTraps)
{
    namespace mt=::uwvm2::extension::memtag;
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) { ::fast_io::fast_terminate(); }
    constexpr auto descriptor{mt::find_instruction(static_cast<unsigned>(Operation))};
    static_assert(descriptor!=nullptr && Operation!=mt::opcode::add);
    // The emitter validates the selected address type then zero extends i32
    // values into these exact i64 ABI carriers on every host architecture.
    ::std::array<Address,4> arguments{static_cast<Address>(first),static_cast<Address>(second),
                                    static_cast<Address>(third),static_cast<Address>(fourth)};
    // Select at compilation, so ordinary execution has no journal/TLS branch.
    auto const result{[&]() noexcept
    {
        if constexpr(Journal)
        {
            auto const entropy=[&](::std::uint8_t& value) noexcept
            {
                return ::uwvm2::runtime::lib::llvm_jit_checkpoint_memtag_entropy(owner,
                    static_cast<unsigned>(Operation),sizeof(Address)*CHAR_BIT,value);
            };
            return ::uwvm2::runtime::memtag::execute<true,Address,Shared>(*memory,Operation,
                ::std::span<Address const>{arguments.data(),descriptor->operand_count},entropy);
        }
        else
        {
            return ::uwvm2::runtime::memtag::execute<true,Address,Shared>(*memory,
                ::std::integral_constant<mt::opcode,Operation>{},
                ::std::span<Address const>{arguments.data(),descriptor->operand_count},
                &::uwvm2::runtime::memtag::next_random_tag);
        }
    }()};
    if(!result) [[unlikely]]
    { llvm_jit_memtag_operation_failure<ManagedTraps>(*memory,first,descriptor->operand_count>1u ? second : 1u,result.operation); }
    return result.operation.value;
}

// Direct call-free leaf bridges for shared ADM16 allocations (uncontended
// try-lock CAS(0->3) + 1-cycle release store(0)); contended/edge cases fall
// back to the full blocking llvm_jit_memtag_operation_bridge.
template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::noinline,gnu::cold]] inline ::std::uint64_t llvm_jit_adm16_shared_allocation_slow(
    ::std::uintptr_t owner,::std::uint64_t input,::std::uint64_t length) noexcept
{
    return llvm_jit_memtag_operation_bridge<Operation,::std::uint64_t,true>(owner,input,length,0u,0u);
}

#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::noinline,gnu::cold]] inline ::std::uint64_t llvm_jit_adm16_shared_allocation_ros_slow(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input,::std::uint64_t length) noexcept
{
    ::uwvm2::runtime::lib::llvm_jit_publish_ros_provenance(token);
    return llvm_jit_memtag_operation_bridge<Operation,::std::uint64_t,true>(owner,input,length,0u,0u);
}
#endif

#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::target("bmi2,popcnt"),gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_shared_granule_bridge_bmi2(
    ::std::uintptr_t owner,::std::uint64_t input) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_shared_one_granule_bmi2<Operation>(*memory,input,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_shared_allocation_slow<Operation>(owner,input,::uwvm2::extension::memtag::granule_size);
}

template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::target("bmi2,popcnt"),gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_shared_allocation_bridge_bmi2(
    ::std::uintptr_t owner,::std::uint64_t input,::std::uint64_t length) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_shared_allocation_bmi2<Operation>(*memory,input,length,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_shared_allocation_slow<Operation>(owner,input,length);
}

#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::target("bmi2,popcnt"),gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_shared_granule_ros_bridge_bmi2(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_shared_one_granule_bmi2<Operation>(*memory,input,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_shared_allocation_ros_slow<Operation>(token,owner,input,::uwvm2::extension::memtag::granule_size);
}

template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::target("bmi2,popcnt"),gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_shared_allocation_ros_bridge_bmi2(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input,::std::uint64_t length) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_shared_allocation_bmi2<Operation>(*memory,input,length,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_shared_allocation_ros_slow<Operation>(token,owner,input,length);
}
#endif
#endif

template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_shared_granule_bridge(
    ::std::uintptr_t owner,::std::uint64_t input) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_shared_one_granule<Operation>(*memory,input,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_shared_allocation_slow<Operation>(owner,input,::uwvm2::extension::memtag::granule_size);
}

template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_shared_allocation_bridge(
    ::std::uintptr_t owner,::std::uint64_t input,::std::uint64_t length) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_shared_allocation<Operation>(*memory,input,length,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_shared_allocation_slow<Operation>(owner,input,length);
}

#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_shared_granule_ros_bridge(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_shared_one_granule<Operation>(*memory,input,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_shared_allocation_ros_slow<Operation>(token,owner,input,::uwvm2::extension::memtag::granule_size);
}

template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::noinline]] inline ::std::uint64_t llvm_jit_adm16_shared_allocation_ros_bridge(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input,::std::uint64_t length) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value;
    if(::uwvm2::runtime::memtag::try_leaf_adm16_shared_allocation<Operation>(*memory,input,length,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_shared_allocation_ros_slow<Operation>(token,owner,input,length);
}
#endif

template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::noinline,gnu::cold]] inline ::std::uint64_t llvm_jit_adm16_private_raw_store_slow(::std::uintptr_t owner,
    ::std::uint64_t input,::std::uint64_t length) noexcept
{
    return llvm_jit_memtag_operation_bridge<Operation,::std::uint64_t,false>(owner,input,length,0u,0u);
}

template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard]] inline ::std::uint64_t llvm_jit_adm16_private_raw_store_bridge(::std::uintptr_t owner,
    ::std::uint64_t input,::std::uint64_t length,::std::size_t minimum) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value{};
    if(::uwvm2::runtime::memtag::try_short_adm16_private_raw_store<Operation, runtime_native_memory_t, TagStart>(*memory,input,length,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_raw_store_slow<Operation>(owner,input,length);
}

template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard]] inline ::std::uint64_t llvm_jit_adm16_private_raw_store_granule_bridge(::std::uintptr_t owner,
    ::std::uint64_t input,::std::size_t minimum) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value{};
    if(::uwvm2::runtime::memtag::try_short_adm16_private_raw_store<Operation, runtime_native_memory_t, TagStart>(
           *memory,input,::uwvm2::extension::memtag::granule_size,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_raw_store_slow<Operation>(owner,input,::uwvm2::extension::memtag::granule_size);
}

#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
template<::uwvm2::extension::memtag::opcode Operation>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::noinline,gnu::cold]] inline ::std::uint64_t llvm_jit_adm16_private_raw_store_ros_slow(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input,::std::uint64_t length) noexcept
{
    ::uwvm2::runtime::lib::llvm_jit_publish_ros_provenance(token);
    return llvm_jit_memtag_operation_bridge<Operation,::std::uint64_t,false>(owner,input,length,0u,0u);
}

template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard]] inline ::std::uint64_t llvm_jit_adm16_private_raw_store_ros_bridge(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input,::std::uint64_t length,::std::size_t minimum) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value{};
    if(::uwvm2::runtime::memtag::try_short_adm16_private_raw_store<Operation, runtime_native_memory_t, TagStart>(*memory,input,length,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_raw_store_ros_slow<Operation>(token,owner,input,length);
}

template<::uwvm2::extension::memtag::opcode Operation, unsigned TagStart = 60u>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard]] inline ::std::uint64_t llvm_jit_adm16_private_raw_store_granule_ros_bridge(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input,::std::size_t minimum) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value{};
    if(::uwvm2::runtime::memtag::try_short_adm16_private_raw_store<Operation, runtime_native_memory_t, TagStart>(
           *memory,input,::uwvm2::extension::memtag::granule_size,minimum,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_raw_store_ros_slow<Operation>(token,owner,input,::uwvm2::extension::memtag::granule_size);
}
#endif

UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::noinline,gnu::cold]] inline ::std::uint64_t llvm_jit_adm16_private_random_slow(
    ::std::uintptr_t owner,::std::uint64_t input) noexcept
{
    return llvm_jit_memtag_operation_bridge<::uwvm2::extension::memtag::opcode::random,::std::uint64_t,false>(owner,input,0u,0u,0u);
}

template<unsigned TagStart = 60u>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard]] inline ::std::uint64_t llvm_jit_adm16_private_random_bridge(
    ::std::uintptr_t owner,::std::uint64_t input) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value{};
    if(::uwvm2::runtime::memtag::try_leaf_adm16_private_random<runtime_native_memory_t, TagStart>(*memory,input,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_random_slow(owner,input);
}

#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard,gnu::noinline,gnu::cold]] inline ::std::uint64_t llvm_jit_adm16_private_random_ros_slow(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input) noexcept
{
    ::uwvm2::runtime::lib::llvm_jit_publish_ros_provenance(token);
    return llvm_jit_adm16_private_random_slow(owner,input);
}

template<unsigned TagStart = 60u>
UWVM_LLVM_JIT_MEMTAG_FAST_CC [[nodiscard]] inline ::std::uint64_t llvm_jit_adm16_private_random_ros_bridge(
    ::std::uintptr_t token,::std::uintptr_t owner,::std::uint64_t input) noexcept
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) [[unlikely]] { ::fast_io::fast_terminate(); }
    ::std::uint64_t value{};
    if(::uwvm2::runtime::memtag::try_leaf_adm16_private_random<runtime_native_memory_t, TagStart>(*memory,input,value)) [[likely]]
    { return value; }
    return llvm_jit_adm16_private_random_ros_slow(token,owner,input);
}
#endif
template<unsigned TagStart = 60u>
[[nodiscard]] inline ::llvm::Value* emit_private_adm16_random_call(::llvm::IRBuilder<>& b,
    ::llvm::FunctionType* type, ::uwvm2::utils::container::u8string_view name,
    ::llvm::ArrayRef<::llvm::Value*> arguments) noexcept
{
    auto mark_low60{[&](::llvm::Value* target, unsigned index) noexcept
    {
        if(auto* fn=::llvm::dyn_cast_or_null<::llvm::Function>(target))
        {
            constexpr char const* property{TagStart == 60u ? "uwvm.memtag.preserves.low60" : "uwvm.memtag.preserves.tag56"};
            fn->addParamAttr(index,::llvm::Attribute::get(b.getContext(),property));
            fn->setCallingConv(llvm_jit_memtag_fast_calling_conv);
            fn->setDoesNotThrow();
            if(!::uwvm2::extension::memtag::pure_asynchronous_requested() &&
               !::uwvm2::extension::memtag::logging_requested())
            {
                fn->setMemoryEffects(::llvm::MemoryEffects::inaccessibleMemOnly());
            }
            fn->getParent()->getOrInsertNamedMetadata(property);
        }
    }};
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
    if(auto* token=llvm_jit_ros_provenance(b))
    {
        ::llvm::SmallVector<::llvm::Type*,4> types{token->getType()};
        types.append(type->param_begin(),type->param_end());
        auto* signature=::llvm::FunctionType::get(type->getReturnType(),types,false);
        auto* target=get_llvm_runtime_bridge_function_symbol_value<llvm_jit_adm16_private_random_ros_bridge<TagStart>>(b,signature,name);
        if(!target) { return nullptr; }
        mark_low60(target,2u);
        ::llvm::SmallVector<::llvm::Value*,4> values{token};
        values.append(arguments.begin(),arguments.end());
        auto* call=b.CreateCall(signature,target,values);
        call->setDoesNotThrow();
        return apply_llvm_jit_calling_conv(call,llvm_jit_memtag_fast_calling_conv);
    }
#endif
    auto* target=get_llvm_runtime_bridge_function_symbol_value<llvm_jit_adm16_private_random_bridge<TagStart>>(b,type,name);
    if(!target) { return nullptr; }
    mark_low60(target,1u);
    auto* call=b.CreateCall(type,target,arguments);
    call->setDoesNotThrow();
    return apply_llvm_jit_calling_conv(call,llvm_jit_memtag_fast_calling_conv);
}
#undef UWVM_LLVM_JIT_MEMTAG_FAST_CC

template<typename Address,bool Shared,bool ManagedTraps=false>
inline void llvm_jit_memtag_fill_bridge(::std::uintptr_t owner,::std::uint64_t destination,
    ::std::uint64_t value,::std::uint64_t bytes) noexcept(!ManagedTraps)
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) { ::fast_io::fast_terminate(); }
    auto const byte{static_cast<::std::byte>(value)};
    auto const checked{::uwvm2::runtime::memtag::with_guest_access<Address,Shared>(*memory,static_cast<Address>(destination),0u,bytes,
        [&](::std::span<::std::byte> data) noexcept
        {
            if constexpr(Shared)
            {
                auto* ptr{data.data()};
                auto rem{data.size()};
                auto const u8v{::std::to_integer<::std::uint8_t>(byte)};
                if constexpr(::std::atomic_ref<::std::uint64_t>::is_always_lock_free)
                {
                    constexpr auto word_align{::std::atomic_ref<::std::uint64_t>::required_alignment};
                    auto const word{static_cast<::std::uint64_t>(u8v) * UINT64_C(0x0101010101010101)};
                    while(rem != 0uz && (reinterpret_cast<::std::uintptr_t>(ptr) & (word_align - 1uz)) != 0uz)
                    { ::std::atomic_ref<::std::byte>(*ptr++).store(byte,::std::memory_order_relaxed); --rem; }
                    while(rem >= 8uz)
                    { ::std::atomic_ref<::std::uint64_t>(*reinterpret_cast<::std::uint64_t*>(ptr)).store(word,::std::memory_order_relaxed); ptr += 8uz; rem -= 8uz; }
                }
                while(rem-- != 0uz) { ::std::atomic_ref<::std::byte>(*ptr++).store(byte,::std::memory_order_relaxed); }
            }
            else if(!data.empty()) { ::std::memset(data.data(),static_cast<int>(byte),data.size()); }
        })};
    if(!checked) { llvm_jit_memtag_access_failure<ManagedTraps>(*memory,destination,0u,bytes,checked); }
}

template<typename Destination,typename Source,bool ManagedTraps=false>
inline void llvm_jit_memtag_copy_bridge(::std::uintptr_t destination_owner,::std::uintptr_t source_owner,
    ::std::uint64_t destination,::std::uint64_t source,::std::uint64_t bytes) noexcept(!ManagedTraps)
{
    auto const* destination_memory{reinterpret_cast<runtime_native_memory_t const*>(destination_owner)};
    auto const* source_memory{reinterpret_cast<runtime_native_memory_t const*>(source_owner)};
    if(destination_memory==nullptr || source_memory==nullptr) { ::fast_io::fast_terminate(); }
    auto const checked{::uwvm2::runtime::memtag::with_guest_copy(*destination_memory,*source_memory,
        static_cast<Destination>(destination),static_cast<Source>(source),bytes,
        [&](::std::span<::std::byte> destination_data,::std::span<::std::byte> source_data) noexcept
        {
            if(destination_data.empty()) { return; }
            bool const destination_shared{::uwvm2::runtime::wasm_threads::is_shared(*destination_memory)};
            bool const source_shared{::uwvm2::runtime::wasm_threads::is_shared(*source_memory)};
            if(!destination_shared && !source_shared)
            { ::std::memmove(destination_data.data(),source_data.data(),destination_data.size());return; }
            auto transfer{[&](::std::size_t index) noexcept
            {
                auto const byte{source_shared ? ::std::atomic_ref<::std::byte>(source_data[index]).load(::std::memory_order_relaxed) :
                                                source_data[index]};
                if(destination_shared) { ::std::atomic_ref<::std::byte>(destination_data[index]).store(byte,::std::memory_order_relaxed); }
                else { destination_data[index]=byte; }
            }};
            auto const dst{reinterpret_cast<::std::uintptr_t>(destination_data.data())};
            auto const src{reinterpret_cast<::std::uintptr_t>(source_data.data())};
            if(dst>src && dst-src<destination_data.size())
            { for(auto index{destination_data.size()};index!=0u;) { transfer(--index); } }
            else
            {
                ::std::size_t index{};
                auto const total{destination_data.size()};
                if constexpr(::std::atomic_ref<::std::uint64_t>::is_always_lock_free)
                {
                    constexpr auto word_align{::std::atomic_ref<::std::uint64_t>::required_alignment};
                    if((dst & (word_align - 1uz)) == (src & (word_align - 1uz)) && total >= word_align * 2uz)
                    {
                        while(index < total && ((dst + index) & (word_align - 1uz)) != 0uz) { transfer(index++); }
                        while(index + 8uz <= total)
                        {
                            ::std::uint64_t w{};
                            if(source_shared)
                            { w = ::std::atomic_ref<::std::uint64_t>(*reinterpret_cast<::std::uint64_t*>(source_data.data() + index)).load(::std::memory_order_relaxed); }
                            else { ::std::memcpy(&w, source_data.data() + index, 8uz); }
                            if(destination_shared)
                            { ::std::atomic_ref<::std::uint64_t>(*reinterpret_cast<::std::uint64_t*>(destination_data.data() + index)).store(w,::std::memory_order_relaxed); }
                            else { ::std::memcpy(destination_data.data() + index, &w, 8uz); }
                            index += 8uz;
                        }
                    }
                }
                for(;index!=total;++index) { transfer(index); }
            }
        })};
    if(!checked)
    { llvm_jit_memtag_access_failure<ManagedTraps>(checked.source_failed ? *source_memory : *destination_memory,
        checked.source_failed ? source : destination,0u,bytes,checked.access); }
}

template<typename Address,bool Shared,bool ManagedTraps=false>
inline void llvm_jit_memtag_init_bridge(::std::uintptr_t owner,::std::uintptr_t module_owner,
    ::std::uint64_t index,::std::uint64_t destination,::std::uint64_t source,::std::uint64_t bytes) noexcept(!ManagedTraps)
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    auto const* module{reinterpret_cast<runtime_module_storage_t const*>(module_owner)};
    if(memory==nullptr || module==nullptr || index>=module->local_defined_data_vec_storage.size()) { ::fast_io::fast_terminate(); }
    auto const& data{module->local_defined_data_vec_storage.index_unchecked(static_cast<::std::size_t>(index)).data};
    auto const payload{::uwvm2::uwvm::runtime::storage::load_wasm_data_segment_payload(data)};
    if((payload.byte_begin==nullptr)!=(payload.byte_end==nullptr)) { ::fast_io::fast_terminate(); }
    auto const source_size{payload.byte_begin==nullptr ? 0u : static_cast<::std::size_t>(payload.byte_end-payload.byte_begin)};
    if(bytes>source_size || source>source_size-bytes)
    {
        auto const size{bytes>SIZE_MAX ? SIZE_MAX : static_cast<::std::size_t>(bytes)};
        if constexpr(ManagedTraps)
        { ::uwvm2::runtime::lib::llvm_jit_managed_memory_trap(memory->diagnostic_owner_memory_index,0u,source,0u,source_size,size,0u,0u); }
        else
        { ::uwvm2::runtime::lib::llvm_jit_memory_out_of_bounds_trap(memory->diagnostic_owner_memory_index,0u,source,0u,source_size,size,0u,0u); }
        ::fast_io::fast_terminate();
    }
    auto const checked{::uwvm2::runtime::memtag::with_guest_access<Address,Shared>(*memory,static_cast<Address>(destination),0u,bytes,
        [&](::std::span<::std::byte> destination_data) noexcept
        {
            if(destination_data.empty()) { return; }
            auto const begin{payload.byte_begin+static_cast<::std::size_t>(source)};
            if constexpr(Shared)
            { for(::std::size_t i{};i!=destination_data.size();++i)
              { ::std::atomic_ref<::std::byte>(destination_data[i]).store(begin[i],::std::memory_order_relaxed); } }
            else { ::std::memcpy(destination_data.data(),begin,destination_data.size()); }
        })};
    if(!checked) { llvm_jit_memtag_access_failure<ManagedTraps>(*memory,destination,0u,bytes,checked); }
}

template<unsigned Operation,typename Address,bool Shared,bool ManagedTraps=false,bool Journal=false>
[[nodiscard]] inline ::std::uint64_t llvm_jit_memtag_wait_notify_bridge(::std::uintptr_t owner,::std::uint64_t offset,
    ::std::uint64_t pointer,::std::uint64_t expected,::std::int64_t timeout) noexcept(!ManagedTraps)
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) { ::fast_io::fast_terminate(); }
    if constexpr(Journal)
    {
        struct arguments {::std::uintptr_t owner;::std::uint64_t offset,pointer,expected;::std::int64_t timeout;};
        arguments args{owner,offset,pointer,expected,timeout};
        return ::uwvm2::runtime::lib::llvm_jit_checkpoint_wait(owner,Operation,sizeof(Address)*CHAR_BIT,
            offset,pointer,expected,timeout,::std::addressof(args),+[](void* opaque)->::std::uint64_t
            {auto const& args=*static_cast<arguments*>(opaque);return llvm_jit_memtag_wait_notify_bridge<Operation,Address,Shared,ManagedTraps,false>(
                args.owner,args.offset,args.pointer,args.expected,args.timeout);});
    }
    constexpr ::std::size_t bytes{Operation==2u ? 8u : 4u};
    auto const result{::uwvm2::runtime::memtag::wait_notify<Operation,Address,Shared>(
        *memory,static_cast<Address>(pointer),offset,expected,timeout)};
    if(!result.access) { llvm_jit_memtag_access_failure<ManagedTraps>(*memory,pointer,offset,bytes,result.access); }
    namespace waiting=::uwvm2::runtime::wasm_threads;
    using trap=::uwvm2::runtime::lib::llvm_jit_trap_kind;
    trap failure{trap::runtime_invariant_failure};
    switch(result.wait.status)
    {
        case waiting::wait_status::notified:case waiting::wait_status::not_equal:case waiting::wait_status::timed_out:
            return Operation==0u ? result.wait.notified : static_cast<unsigned>(result.wait.status);
        case waiting::wait_status::unaligned:failure=trap::unaligned_atomic;break;
        case waiting::wait_status::out_of_bounds:
            llvm_jit_memtag_access_failure<ManagedTraps>(*memory,pointer,offset,bytes,
                {.error=::uwvm2::extension::memtag::access_error::out_of_bounds,.address=result.access.address});
        case waiting::wait_status::not_shared:failure=trap::atomic_wait_non_shared;break;
        case waiting::wait_status::cancelled:
            if constexpr(ManagedTraps) { ::uwvm2::runtime::lib::details::llvm_jit_debug_cancelled_wait_abi_bridge(); }
            failure=trap::atomic_wait_cancelled;break;
        case waiting::wait_status::unavailable:failure=trap::atomic_wait_unavailable;break;
        case waiting::wait_status::too_many_waiters:failure=trap::atomic_wait_limit;break;
    }
    if constexpr(ManagedTraps) { ::uwvm2::runtime::lib::llvm_jit_managed_runtime_trap(failure,0u,0u); }
    else { ::uwvm2::runtime::lib::llvm_jit_runtime_trap(failure,0u,0u); }
    ::fast_io::fast_terminate();
}
// Blocking leaves retain genuine Wasm debug activation while sleeping. Other
// MTE bridges retain the same foreign-host isolation as ordinary memory helpers.
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint32_t,false,false>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint32_t,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint32_t,true,false>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint32_t,true,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint64_t,false,false>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint64_t,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint64_t,true,false>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint64_t,true,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint32_t,false,false>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint32_t,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint32_t,true,false>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint32_t,true,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint64_t,false,false>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint64_t,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint64_t,true,false>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint64_t,true,true>>{true};

template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<0u,::std::uint32_t,false,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<0u,::std::uint32_t,false,true,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<0u,::std::uint32_t,true,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<0u,::std::uint32_t,true,true,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<0u,::std::uint64_t,false,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<0u,::std::uint64_t,false,true,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<0u,::std::uint64_t,true,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<0u,::std::uint64_t,true,true,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint32_t,false,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint32_t,false,true,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint32_t,true,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint32_t,true,true,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint64_t,false,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint64_t,false,true,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint64_t,true,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<1u,::std::uint64_t,true,true,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint32_t,false,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint32_t,false,true,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint32_t,true,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint32_t,true,true,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint64_t,false,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint64_t,false,true,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint64_t,true,false,true>>{true};
template<> inline constexpr bool llvm_jit_debug_control_bridge<llvm_jit_memtag_wait_notify_bridge<2u,::std::uint64_t,true,true,true>>{true};

// Checked leaves return faults by value. The ordinary wrapper and actual
// threaded ChildLease wrapper keep distinct trap/ownership authority; neither
// can unwind or report a group failure while a tag/relocation lease is held.
struct llvm_jit_memtag_data_result
{
    ::uwvm2::extension::memtag::access_result access{};
    ::std::uint64_t value{};
    bool unaligned{};
};
template<typename Address,bool Shared,unsigned ResultBits,::std::size_t Bytes,bool Signed,bool Store>
[[nodiscard]] inline llvm_jit_memtag_data_result llvm_jit_memtag_scalar_access(
    runtime_native_memory_t const& memory,::std::uint64_t offset,::std::uint64_t pointer,::std::uint64_t input) noexcept
{
    static_assert(ResultBits==32u || ResultBits==64u);
    static_assert(Bytes==1u || Bytes==2u || Bytes==4u || Bytes==8u);
    ::std::uint64_t result{};
    auto const move_bytes{[&](::std::span<::std::byte> data) noexcept
        {
            ::std::array<::std::byte,Bytes> temporary{};
            auto* bytes{data.data()};
            if constexpr(Shared)
            {
                bytes=temporary.data();
                if constexpr(!Store) { for(::std::size_t i{};i!=Bytes;++i)
                    { bytes[i]=::std::atomic_ref<::std::byte>(data[i]).load(::std::memory_order_relaxed); } }
            }
            if constexpr(Store)
            {
                if constexpr(Bytes==1u) { llvm_jit_store_little_endian_integer(bytes,static_cast<::std::uint8_t>(input)); }
                else if constexpr(Bytes==2u) { llvm_jit_store_little_endian_integer(bytes,static_cast<::std::uint16_t>(input)); }
                else if constexpr(Bytes==4u) { llvm_jit_store_little_endian_integer(bytes,static_cast<::std::uint32_t>(input)); }
                else { llvm_jit_store_little_endian_integer(bytes,input); }
                if constexpr(Shared) { for(::std::size_t i{};i!=Bytes;++i)
                    { ::std::atomic_ref<::std::byte>(data[i]).store(bytes[i],::std::memory_order_relaxed); } }
            }
            else
            {
                if constexpr(Bytes==1u) { result=llvm_jit_load_little_endian_integer<::std::uint8_t>(bytes); }
                else if constexpr(Bytes==2u) { result=llvm_jit_load_little_endian_integer<::std::uint16_t>(bytes); }
                else if constexpr(Bytes==4u) { result=llvm_jit_load_little_endian_integer<::std::uint32_t>(bytes); }
                else { result=llvm_jit_load_little_endian_integer<::std::uint64_t>(bytes); }
            }
        }};
    auto const checked{[&]() noexcept
    {
        if constexpr(!Shared)
        {
            namespace mt = ::uwvm2::extension::memtag;
            // Outlined accesses from large AOT functions use the same private
            // mmap owner for the length, the shadow and the scalar transfer.
            if(!mt::pure_asynchronous_requested() &&
               (!mt::asymmetric_requested() || !Store || mt::software_asymmetric_fast_trap()) &&
               !mt::logging_requested() && !mt::hardware_checked_access_requested() &&
               !memory.memtag_shadow.hardware_selected() && memory.memory_begin && memory.memory_length_p &&
               ::uwvm2::runtime::memtag::details::configured<Address,false>(memory))
            {
                auto const length{memory.memory_length_p->load(::std::memory_order_acquire)};
                auto const view{memory.memtag_shadow.template view<Address,false>(length)};
                auto const proof{(!Store && mt::store_only_requested())
                    ? view.bounds(static_cast<Address>(pointer), offset, Bytes)
                    : view.template check_private_scalar<Bytes>(static_cast<Address>(pointer), offset)};
                if(proof) { move_bytes({view.native_pointer(memory.memory_begin,proof),Bytes}); }
                return proof;
            }
        }
        return ::uwvm2::runtime::memtag::with_guest_op_access<Store,Address,Shared>(memory,static_cast<Address>(pointer),offset,Bytes,move_bytes);
    }()};
    if constexpr(!Store && Signed && Bytes*8u<ResultBits)
    {
        constexpr auto sign{::std::uint64_t{1u}<<(Bytes*8u-1u)};
        result=(result^sign)-sign;
    }
    if constexpr(ResultBits==32u) { result=static_cast<::std::uint32_t>(result); }
    return {checked,result,false};
}

template<typename Address,bool Shared,unsigned ResultBits,::std::size_t Bytes,bool Signed,bool Store,bool ManagedTraps=false>
[[nodiscard]] inline ::std::uint64_t llvm_jit_memtag_scalar_bridge(::std::uintptr_t owner,
    ::std::uint64_t offset,::std::uint64_t pointer,::std::uint64_t input) noexcept(!ManagedTraps)
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) { ::fast_io::fast_terminate(); }
    auto const result{llvm_jit_memtag_scalar_access<Address,Shared,ResultBits,Bytes,Signed,Store>(*memory,offset,pointer,input)};
    if(!result.access) { llvm_jit_memtag_access_failure<ManagedTraps>(*memory,pointer,offset,Bytes,result.access); }
    return result.value;
}

template<llvm_jit_simd_code Op,typename Address,bool Shared,bool ManagedTraps=false>
inline void llvm_jit_memtag_simd_bridge(::std::uintptr_t owner,::std::uint64_t offset,::std::uint64_t pointer,
    ::std::uintptr_t vector_address,::std::uint64_t lane,::std::uintptr_t result_address) noexcept(!ManagedTraps)
{
    constexpr bool store{Op==llvm_jit_simd_code::v128_store || Op==llvm_jit_simd_code::v128_store8_lane ||
        Op==llvm_jit_simd_code::v128_store16_lane || Op==llvm_jit_simd_code::v128_store32_lane || Op==llvm_jit_simd_code::v128_store64_lane};
    constexpr bool lane_load{Op==llvm_jit_simd_code::v128_load8_lane || Op==llvm_jit_simd_code::v128_load16_lane ||
        Op==llvm_jit_simd_code::v128_load32_lane || Op==llvm_jit_simd_code::v128_load64_lane};
    constexpr auto width{llvm_jit_simd_details::simd_memory_access_size<Op>()};
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) { ::fast_io::fast_terminate(); }
    runtime_wasm_v128 value{};
    if constexpr(store || lane_load) { value=llvm_jit_simd_read_bridge_value<runtime_wasm_v128>(vector_address); }
    auto const checked{::uwvm2::runtime::memtag::with_guest_op_access<store,Address,Shared>(*memory,static_cast<Address>(pointer),offset,width,
        [&](::std::span<::std::byte> data) noexcept
        {
            ::std::array<::std::byte,width> temporary{};
            auto* bytes{data.data()};
            if constexpr(Shared)
            {
                bytes=temporary.data();
                if constexpr(!store) { for(::std::size_t i{};i!=width;++i)
                    { bytes[i]=::std::atomic_ref<::std::byte>(data[i]).load(::std::memory_order_relaxed); } }
            }
            if constexpr(store)
            {
                llvm_jit_simd_details::eval_memory_store<Op>(bytes,value,static_cast<llvm_jit_simd_details::u8>(lane));
                if constexpr(Shared) { for(::std::size_t i{};i!=width;++i)
                    { ::std::atomic_ref<::std::byte>(data[i]).store(bytes[i],::std::memory_order_relaxed); } }
            }
            else { value=llvm_jit_simd_details::eval_memory_load<Op>(bytes,value,static_cast<llvm_jit_simd_details::u8>(lane)); }
        })};
    if(!checked) { llvm_jit_memtag_access_failure<ManagedTraps>(*memory,pointer,offset,width,checked); }
    if constexpr(!store) { llvm_jit_simd_write_bridge_value(result_address,value); }
}

template<typename Address,bool Shared>
[[nodiscard]] inline llvm_jit_memtag_data_result llvm_jit_memtag_atomic_access(
    runtime_native_memory_t const& memory,::std::uint64_t offset,::std::uint64_t pointer,
    ::std::uint64_t input,::std::uint64_t expected,::std::uint64_t opcode) noexcept
{
    namespace atomic=::uwvm2::validation::standard::wasm3;
    namespace operations=::uwvm2::runtime::compiler::shared::wasm_threads;
    using kind=atomic::atomic_instruction_kind;
    if(opcode<0x10u || opcode>0x4eu) { ::fast_io::fast_terminate(); }
    auto const descriptor{atomic::describe_atomic_instruction(static_cast<::std::uint32_t>(opcode))};
    auto const bytes{::std::size_t{1u}<<descriptor.natural_alignment};
    // Match direct LLVM and interpreter atomics without reading a tag or
    // forming a native pointer for an already invalid unaligned access.
    auto const canonical{memory.memtag_shadow.canonical_address(pointer)};
    if(((canonical+offset)&(bytes-1u))!=0u) { return {.unaligned=true}; }
    ::std::uint64_t result{};
    auto const run_atomic{[&](::std::byte* ptr) noexcept
    {
        auto execute{[&]<::std::size_t Bytes>() noexcept
        {
            switch(descriptor.kind)
            {
                case kind::load:result=operations::atomic_load_le<Bytes>(ptr);break;
                case kind::store:operations::atomic_store_le<Bytes>(ptr,input);break;
                case kind::add:result=operations::atomic_rmw_le<operations::atomic_rmw_operation::add,Bytes>(ptr,input);break;
                case kind::sub:result=operations::atomic_rmw_le<operations::atomic_rmw_operation::sub,Bytes>(ptr,input);break;
                case kind::and_:result=operations::atomic_rmw_le<operations::atomic_rmw_operation::and_,Bytes>(ptr,input);break;
                case kind::or_:result=operations::atomic_rmw_le<operations::atomic_rmw_operation::or_,Bytes>(ptr,input);break;
                case kind::xor_:result=operations::atomic_rmw_le<operations::atomic_rmw_operation::xor_,Bytes>(ptr,input);break;
                case kind::exchange:result=operations::atomic_rmw_le<operations::atomic_rmw_operation::exchange,Bytes>(ptr,input);break;
                case kind::compare_exchange:result=operations::atomic_rmw_le<operations::atomic_rmw_operation::compare_exchange,Bytes>(ptr,input,expected);break;
                default: ::fast_io::fast_terminate();
            }
        }};
        switch(bytes)
        {
            case 1u:execute.template operator()<1u>();break;case 2u:execute.template operator()<2u>();break;
            case 4u:execute.template operator()<4u>();break;case 8u:execute.template operator()<8u>();break;
            default: ::fast_io::fast_terminate();
        }
    }};
    auto const checked{[&]() noexcept
    {
        namespace mt = ::uwvm2::extension::memtag;
        // Fast path for synchronous software shared/private atomics: alignment
        // guarantees a 1/2/4/8-byte atomic lies within a single 16-byte granule.
        if(!mt::pure_asynchronous_requested() &&
           (!mt::asymmetric_requested() || descriptor.kind == kind::load || mt::software_asymmetric_fast_trap()) &&
           !mt::logging_requested() && !mt::hardware_checked_access_requested() &&
           !memory.memtag_shadow.hardware_selected() && memory.memory_begin && memory.memory_length_p &&
           memory.memtag_shadow.tag_data() &&
           ::uwvm2::runtime::memtag::details::configured<Address,Shared>(memory)) [[likely]]
        {
            auto const length{memory.memory_length_p->load(::std::memory_order_acquire)};
            if(offset <= UINT64_MAX - canonical) [[likely]]
            {
                auto const eff{canonical + offset};
                if(eff <= length && bytes <= length - eff && length <= memory.memtag_shadow.prepared_memory_bytes()) [[likely]]
                {
                    auto const ptr_tag{static_cast<::std::uint8_t>((static_cast<Address>(pointer) >> memory.memtag_shadow.tag_start_bit()) & 15u)};
                    return memory.memtag_shadow.template with_shared_tag_lease<Shared>([&]() noexcept -> mt::access_result
                    {
                        if(mt::access_checks_enabled && !(descriptor.kind == kind::load && mt::store_only_requested()))
                        {
                            auto const granule{static_cast<::std::size_t>(eff >> 4u)};
                            ::std::uint8_t actual{};
                            if constexpr(Shared)
                            { actual = static_cast<::std::atomic<::std::uint8_t> const*>(memory.memtag_shadow.tag_data())[granule].load(::std::memory_order_relaxed); }
                            else
                            { actual = static_cast<::std::uint8_t const*>(memory.memtag_shadow.tag_data())[granule]; }
                            if(actual != ptr_tag) [[unlikely]]
                            {
                                return {.error=mt::access_error::tag_mismatch,.address=eff,
                                        .mismatch_granule=static_cast<::std::uint64_t>(granule) << 4u,
                                        .pointer_tag=ptr_tag,.allocation_tag=actual};
                            }
                        }
                        run_atomic(memory.memory_begin + static_cast<::std::size_t>(eff));
                        return {.address=eff,.pointer_tag=ptr_tag};
                    });
                }
            }
        }
        return descriptor.kind == kind::load
            ? ::uwvm2::runtime::memtag::with_guest_op_access<false,Address,Shared>(memory,static_cast<Address>(pointer),offset,bytes,
                [&](::std::span<::std::byte> data) noexcept { run_atomic(data.data()); })
            : ::uwvm2::runtime::memtag::with_guest_op_access<true,Address,Shared>(memory,static_cast<Address>(pointer),offset,bytes,
                [&](::std::span<::std::byte> data) noexcept { run_atomic(data.data()); });
    }()};
    return {checked,descriptor.result_i64 ? result : static_cast<::std::uint32_t>(result),false};
}

template<typename Address,bool Shared,bool ManagedTraps=false>
[[nodiscard]] inline ::std::uint64_t llvm_jit_memtag_atomic_bridge(::std::uintptr_t owner,
    ::std::uint64_t offset,::std::uint64_t pointer,::std::uint64_t input,::std::uint64_t expected,::std::uint64_t opcode) noexcept(!ManagedTraps)
{
    auto const* memory{reinterpret_cast<runtime_native_memory_t const*>(owner)};
    if(memory==nullptr) { ::fast_io::fast_terminate(); }
    auto const result{llvm_jit_memtag_atomic_access<Address,Shared>(*memory,offset,pointer,input,expected,opcode)};
    auto const descriptor{::uwvm2::validation::standard::wasm3::describe_atomic_instruction(static_cast<::std::uint32_t>(opcode))};
    auto const bytes{::std::size_t{1u}<<descriptor.natural_alignment};
    if(!result.access) { llvm_jit_memtag_access_failure<ManagedTraps>(*memory,pointer,offset,bytes,result.access); }
    if(result.unaligned)
    {
        if constexpr(ManagedTraps)
        { ::uwvm2::runtime::lib::llvm_jit_managed_runtime_trap(::uwvm2::runtime::lib::llvm_jit_trap_kind::unaligned_atomic,0u,0u); }
        else { ::uwvm2::runtime::lib::llvm_jit_runtime_trap(::uwvm2::runtime::lib::llvm_jit_trap_kind::unaligned_atomic,0u,0u); }
        ::fast_io::fast_terminate();
    }
    return result.value;
}
