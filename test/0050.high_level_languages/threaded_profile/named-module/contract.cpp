// SPDX-License-Identifier: Apache-2.0
// Genuine module consumer, no project .h ownership escape or alternate provider.
#include <array>
#include <cassert>
#include <cstdint>
#include <limits>
#include <type_traits>
#ifdef NDEBUG
#error "Assertions are the contract; compile without NDEBUG."
#endif
#include <uwvm2/utils/macro/push_macros.h>
#include <uwvm2/uwvm/runtime/macro/push_macros.h>
#include <uwvm2/runtime/lib/uwvm_runtime_threaded_profile_feature.h>
#if !UWVM2_HAS_THREADED_PROFILE_HOST_API
#error "This explicit module contract requires the genuine Linux/TLS/native-thread/C++-exception backend profile."
#endif
import uwvm2.runtime;
import uwvm2.utils.container;
import uwvm2.uwvm.cmdline.params;
import uwvm2.uwvm.cmdline.callback;
import uwvm2.uwvm.cmdline;
import uwvm2.uwvm.run;
import uwvm2.uwvm.runtime.initializer;
import uwvm2.runtime.compiler.uwvm_int.threaded;
import uwvm2.imported.ros;
import uwvm2.uwvm.imported.ros;
import uwvm2.uwvm.imported.ros.policy_state;
extern "C" bool named_module_default_policy() noexcept;
extern "C" void const* named_module_signal_state() noexcept;
extern "C" void const* named_module_ros_state() noexcept;
namespace runtime=::uwvm2::runtime::lib;
namespace detail=::uwvm2::uwvm::cmdline::params::details;
namespace threads=::uwvm2::runtime::wasm_threads;
namespace ros=::uwvm2::uwvm::imported::ros;
static_assert(sizeof(threads::threaded_llvm_ir_limits)==sizeof(::std::size_t));
static_assert(sizeof(threads::threaded_llvm_module_limits)==2u*sizeof(::std::size_t));
static_assert(sizeof(threads::threaded_llvm_limits)==3u*sizeof(::std::size_t));
static_assert(::std::is_trivially_copyable_v<threads::threaded_llvm_limits>);
static_assert(threads::threaded_llvm_limits{}.valid(128u));
static_assert(threads::threaded_llvm_limits{.relocations=65536u}.valid(128u));
static_assert(!threads::threaded_llvm_limits{.relocations=131072u}.valid(67108863u));
static_assert(threads::threaded_llvm_limits{.relocations=131072u}.valid(67108864u));
static_assert(!threads::threaded_llvm_limits{.relocations=SIZE_MAX}.valid(SIZE_MAX));
static_assert(threads::threaded_llvm_ir_limits::maximum_blocks==262144u);
static_assert(threads::threaded_llvm_module_limits{8388608u,2097152u}.valid(536870912u));
static_assert(!threads::threaded_llvm_module_limits{8388608u,2097152u}.valid(536870911u));
static_assert(!threads::threaded_llvm_module_limits{4194304u,2097152u}.valid(268435455u));
static_assert(!threads::threaded_llvm_module_limits{16777217u,4194304u}.valid(SIZE_MAX));
static_assert(!::std::is_default_constructible_v<::uwvm2::uwvm::runtime::initializer::ThreadedChildWorld>);
static_assert(!::std::is_default_constructible_v<::uwvm2::runtime::compiler::uwvm_int::threaded::engine>);
// Strong table references check registration and actual global callback identity.
auto volatile module_thread_callback=&detail::wasi_threads_callback;
auto volatile module_signal_callback=&detail::wasi_thread_signals_callback;
auto volatile module_run=&::uwvm2::uwvm::run::run;
auto volatile module_ros_activate=&ros::host::rmw_client_activate;
auto volatile module_ros_peek=&ros::host::rmw_subscription_peek;
int main()
{
    assert(named_module_default_policy());
    assert(named_module_signal_state()==&detail::wasi_thread_signal_config);
    assert(named_module_ros_state()==&ros::runtime_policy);
    assert(!detail::wasi_thread_signal_config.selected());
    assert(!ros::policy_configured && !ros::policy_any_enabled);
    assert(!detail::wasi_threads_existed && !detail::wasi_thread_signals_existed);
    threads::threaded_llvm_module_limits ir{};
    ::std::size_t code{};
    assert(detail::wasi_threads_parse_code_budget(u8"536870912:4194304:1048576",code,ir));
    assert(code==536870912u && ir.instructions==4194304u && ir.blocks==1048576u);
    assert(detail::wasi_threads_parse_code_budget(u8"536870912:4194304",code,ir));
    assert(code==536870912u && ir.instructions==4194304u && ir.blocks==262144u);
    assert(detail::wasi_threads_parse_code_budget(u8"128:1:1048576",code,ir));
    assert(code==128u && ir.instructions==1u && ir.blocks==1048576u);
    assert(detail::wasi_threads_parse_code_budget(u8"536870912",code,ir));
    assert(code==536870912u && ir.instructions==1048576u && ir.blocks==262144u);
    assert(detail::wasi_threads_parse_code_budget(u8"4096:1",code,ir));
    assert(code==4096u && ir.instructions==1u && ir.blocks==262144u);
    assert(detail::wasi_threads_parse_code_budget(u8"4096:4194304:1",code,ir));
    assert(code==4096u && ir.instructions==4194304u && ir.blocks==1u);
    constexpr ::uwvm2::utils::container::u8string_view invalid_budgets[]{
        u8":1",u8"0:1",u8"128:",u8"128:0",u8"128:4194305",u8"128:1:2:3",
        u8"128:+1",u8"128:-1",u8"128:unlimited",u8"128:18446744073709551616",
        u8"18446744073709551616:1",u8"128::1",u8"128:0:1",u8"128:4194305:1",
        u8"128:1:",u8"128:1:0",u8"128:1:1048577",u8"128:1:+1",u8"128:1:-1",
        u8"128:1:unlimited",u8"128:1:18446744073709551616"};
    for(auto argument : invalid_budgets)
    {
        assert(!detail::wasi_threads_parse_code_budget(argument,code,ir));
        assert(code==4096u && ir.instructions==4194304u && ir.blocks==1u);
    }
    threads::threaded_llvm_ir_limits instruction_only{};
    assert(!detail::wasi_threads_parse_code_budget(u8"128:1:2",code,instruction_only));
    assert(code==4096u && instruction_only.instructions==1048576u);
    assert(detail::wasi_threads_parse_code_budget(u8"536870912:8388608:2097152",code,ir));
    assert(code==536870912u && ir.instructions==8388608u && ir.blocks==2097152u);
    assert(!detail::wasi_threads_parse_code_budget(u8"536870911:8388608:2097152",code,ir));
    assert(code==536870912u && ir.instructions==8388608u && ir.blocks==2097152u);
    threads::threaded_llvm_limits full{};
    constexpr ::uwvm2::utils::container::u8string_view legacy_budgets[]{
        u8"536870912",u8"536870912:4194304",u8"536870912:4194304:1048576"};
    for(auto legacy : legacy_budgets)
    {
        assert(detail::wasi_threads_parse_code_budget(legacy,code,full));
        assert(code==536870912u && full.relocations==131072u);
    }
    assert(detail::wasi_threads_parse_code_budget(u8"128",code,full));
    assert(code==128u && full.relocations==131072u);
    assert(detail::wasi_threads_parse_code_budget(u8"128,relocations=1",code,full));
    assert(code==128u && full.ir.instructions==1048576u && full.ir.blocks==262144u && full.relocations==1u);
    assert(detail::wasi_threads_parse_code_budget(u8"33554944:7:3,relocations=65537",code,full));
    assert(code==33554944u && full.ir.instructions==7u && full.ir.blocks==3u && full.relocations==65537u);
    constexpr ::uwvm2::utils::container::u8string_view invalid_relocations[]{
        u8"33554943,relocations=65537",u8"67108863,relocations=131072",
        u8"128,relocations=0",u8"128,relocations=",u8"128,relocations=+1",
        u8"128,relocations=-1",u8"128,relocations=18446744073709551616",u8"128,relocations=unlimited",
        u8"128,relocations=1,relocations=2",u8"128,",u8"128,unknown=1",u8"128::1,relocations=1"};
    for(auto argument : invalid_relocations)
    {
        assert(!detail::wasi_threads_parse_code_budget(argument,code,full));
        assert(code==33554944u && full.ir.instructions==7u && full.ir.blocks==3u && full.relocations==65537u);
    }
    threads::threaded_profile_limits byte_limits{};
    assert(detail::wasi_threads_derive_limits({1u,2u,1048576u,16777216u,67108864u,65536u},byte_limits));
    assert(!runtime::runtime_threaded_profile_configure_with_ir_limits_host_api(byte_limits,{0u}));
    assert(!runtime::runtime_threaded_profile_configure_with_ir_limits_host_api(byte_limits,{4194305u}));
    assert(!runtime::runtime_threaded_profile_configure_with_llvm_module_limits_host_api(byte_limits,{0u,1u}));
    assert(!runtime::runtime_threaded_profile_configure_with_llvm_module_limits_host_api(byte_limits,{4194305u,1u}));
    assert(!runtime::runtime_threaded_profile_configure_with_llvm_module_limits_host_api(byte_limits,{4194304u,0u}));
    assert(!runtime::runtime_threaded_profile_configure_with_llvm_module_limits_host_api(byte_limits,{4194304u,1048577u}));
    assert(!runtime::runtime_threaded_profile_configure_with_llvm_limits_host_api(byte_limits,{.relocations=0u}));
    assert(!runtime::runtime_threaded_profile_configure_with_llvm_limits_host_api(byte_limits,{.relocations=131073u}));
    assert(!runtime::runtime_threaded_profile_configure_cli_with_llvm_limits_host_api(byte_limits,{.ir={1u,0u}}));
    detail::wasi_thread_signal_policy result{};
    assert(detail::wasi_thread_signals_derive({3u,UINT64_MAX,1u,4096u,100u,100u},result));
    assert(result.channel.cookie==UINT64_MAX && result.channel.read_fd==3u);
    auto const old=result;
    assert(!detail::wasi_thread_signals_derive({2u,UINT64_MAX,1u,4096u,100u,100u},result));
    assert(result.channel.cookie==old.channel.cookie && result.channel.read_fd==old.channel.read_fd);
    ::std::uint64_t parsed=73u;
    assert(detail::wasi_thread_signals_number(u8"00018446744073709551615",parsed) && parsed==UINT64_MAX);
    assert(!detail::wasi_thread_signals_number(u8"18446744073709551616",parsed) && parsed==UINT64_MAX);
    // No module import or purely local parser can issue a Source signal sender.
    assert(!runtime::runtime_threaded_profile_signal_sender_host_api());
    assert(named_module_default_policy());
}
