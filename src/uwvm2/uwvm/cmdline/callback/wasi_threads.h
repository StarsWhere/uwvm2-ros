#pragma once
#ifndef UWVM_MODULE
# include <array>
# include <algorithm>
# include <cstddef>
# include <cstdint>
# include <limits>
# include <fast_io.h>
# include <uwvm2/utils/macro/push_macros.h>
# include <uwvm2/uwvm/runtime/macro/push_macros.h>
# include <uwvm2/uwvm/cmdline/params/impl.h>
# include <uwvm2/uwvm/io/impl.h>
# include <uwvm2/runtime/lib/uwvm_runtime_threaded_profile_api.h>
# if UWVM2_HAS_THREADED_PROFILE_HOST_API
#  include <pthread.h>
# endif
#endif
#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif
UWVM_MODULE_EXPORT namespace uwvm2::uwvm::cmdline::params::details
{
#if defined(UWVM2_HAS_THREADED_PROFILE_HOST_API) && UWVM2_HAS_THREADED_PROFILE_HOST_API
    [[nodiscard]] inline constexpr bool wasi_threads_parse_positive(
        ::uwvm2::utils::container::u8string_view text,::std::size_t& value) noexcept
    {
        if(text.empty())return false;
        ::std::size_t parsed{};
        constexpr auto maximum{(::std::numeric_limits<::std::size_t>::max)()};
        for(auto c:text)
        {
            if(c<u8'0'||c>u8'9')return false;
            auto const digit{static_cast<unsigned>(c-u8'0')};
            if(parsed>(maximum-digit)/10u)return false;
            parsed=parsed*10u+digit;
        }
        if(parsed==0u||parsed==maximum)return false;
        value=parsed;return true;
    }
    [[nodiscard]] inline constexpr bool wasi_threads_parse_code_budget(
        ::uwvm2::utils::container::u8string_view text, ::std::size_t& code,
        ::uwvm2::runtime::wasm_threads::threaded_llvm_ir_limits& ir_limits) noexcept
    {
        auto const separator{text.find_character(u8':')};
        auto const has_limit{separator < text.size()};
        ::std::size_t parsed_code{};
        ::uwvm2::runtime::wasm_threads::threaded_llvm_ir_limits parsed_ir{};
        if(!wasi_threads_parse_positive(has_limit ? text.subview(0u,separator) : text, parsed_code)) { return false; }
        if(has_limit && (!wasi_threads_parse_positive(text.subview(separator+1u),parsed_ir.instructions) ||
                         !parsed_ir.valid())) { return false; }
        code=parsed_code;ir_limits=parsed_ir;
        return true;
    }
    [[nodiscard]] inline constexpr bool wasi_threads_parse_code_budget(
        ::uwvm2::utils::container::u8string_view text, ::std::size_t& code,
        ::uwvm2::runtime::wasm_threads::threaded_llvm_module_limits& limits) noexcept
    {
        using module_limits = ::uwvm2::runtime::wasm_threads::threaded_llvm_module_limits;
        auto const last_separator{text.rfind_character(u8':')};
        auto const first_separator{text.find_character(u8':')};
        if(last_separator == first_separator)
        {
            ::uwvm2::runtime::wasm_threads::threaded_llvm_ir_limits instructions{};
            if(!wasi_threads_parse_code_budget(text,code,instructions)) { return false; }
            limits={instructions.instructions,module_limits::default_blocks};
            return true;
        }
        ::std::size_t bytes{};
        module_limits requested{};
        if(!wasi_threads_parse_positive(text.subview(0u,first_separator),bytes) ||
           !wasi_threads_parse_positive(text.subview(first_separator+1u,last_separator-first_separator-1u),requested.instructions) ||
           !wasi_threads_parse_positive(text.subview(last_separator+1u),requested.blocks) || !requested.valid(bytes)) { return false; }
        code=bytes;
        limits=requested;
        return true;
    }
    [[nodiscard]] inline constexpr bool wasi_threads_parse_code_budget(
        ::uwvm2::utils::container::u8string_view text, ::std::size_t& code,
        ::uwvm2::runtime::wasm_threads::threaded_llvm_limits& limits) noexcept
    {
        ::uwvm2::runtime::wasm_threads::threaded_llvm_limits parsed{};
        auto const comma{text.find_character(u8',')};
        if(comma < text.size())
        {
            constexpr ::uwvm2::utils::container::u8string_view key{u8"relocations="};
            auto const field{text.subview(comma+1u)};
            ::std::size_t count{};
            if(!field.starts_with(key) || !wasi_threads_parse_positive(field.subview(key.size()),count))
            { return false; }
            parsed.relocations=count;
            text=text.subview(0u,comma);
        }
        ::std::size_t bytes{};
        if(!wasi_threads_parse_code_budget(text,bytes,parsed.ir) || !parsed.valid(bytes)) { return false; }
        code=bytes;limits=parsed;
        return true;
    }
    [[nodiscard]] inline bool wasi_threads_derive_limits(::std::array<::std::size_t,6> const& numbers,
        ::uwvm2::runtime::wasm_threads::threaded_profile_limits& output) noexcept
    {
        using limits=::uwvm2::runtime::wasm_threads::threaded_profile_limits;
        constexpr auto maximum{(::std::numeric_limits<::std::size_t>::max)()};
        for(::std::size_t i{};i<numbers.size();++i)if(numbers[i]==0u||(i>=2u&&numbers[i]==maximum))return false;
        auto const active=numbers[0],spawns=numbers[1],stack=numbers[2],storage=numbers[3],code=numbers[4],shared=numbers[5];
        bool const unlimited_active=active==maximum,unlimited_spawns=spawns==maximum;
        if((!unlimited_active&&active>=(1u<<29u))||(!unlimited_spawns&&spawns>=(1u<<29u))||stack<65536u||stack<static_cast<::std::size_t>(PTHREAD_STACK_MIN)||
           stack%65536u!=0u||shared%65536u!=0u||static_cast<::std::uint64_t>(shared)>(1ull<<32u))return false;
        auto const slots=unlimited_active?0u:active+1u; // actual separately owned initial-main0 slot
        auto multiply=[&](::std::size_t each,::std::size_t& product) noexcept
        {if(unlimited_active){product=maximum;return true;}if(slots>maximum/each)return false;product=slots*each;return product!=maximum;};
        limits value{};
        value.max_active_children=active;value.max_spawn_attempts=unlimited_spawns?UINT32_MAX:static_cast<::std::uint32_t>(spawns);
        value.native_stack_bytes=stack;value.compiler_stack_bytes=stack;
        value.max_child_storage_bytes=storage;value.max_child_code_bytes=code;
        // N children + initial-main0 + ONE genuine compiler worker. Each
        // value is TOTAL controlled mmap bytes, including its two guard pages.
        // The actual Group/worker also check native page size and usable stack.
        auto const native_slots=slots+1u;
        if(native_slots>maximum/stack)return false;
        value.max_live_native_stack_bytes=unlimited_active?maximum:native_slots*stack;
        if((!unlimited_active&&value.max_live_native_stack_bytes==maximum)||!multiply(storage,value.max_live_storage_bytes)||
           !multiply(code,value.max_live_code_bytes))return false;
        value.max_value_stack_bytes=(::std::min)(storage/16u,static_cast<::std::size_t>(4194304u))&~static_cast<::std::size_t>(7u);
        value.max_control_frames=(::std::min)(storage/4096u,static_cast<::std::size_t>(8192u));
        value.max_call_frames=(::std::min)(storage/65536u,static_cast<::std::size_t>(2048u));
        value.max_table_elements=(::std::min)(storage/128u,static_cast<::std::size_t>(65536u));
        value.max_local_memory_bytes=storage;value.max_shared_memory_bytes=shared;
        value.max_total_segment_bytes=(::std::min)(storage/8u,static_cast<::std::size_t>(64u*1024u*1024u));
        auto& init=value.initializer;
        init.max_runtime_modules=(::std::max)(static_cast<::std::size_t>(2u),storage/4096u);
        init.max_imported_functions=(::std::min)(code/4u,static_cast<::std::size_t>(4096u));
        init.max_imported_tables=(::std::min)(storage/256u,static_cast<::std::size_t>(4096u));init.max_imported_memories=(::std::min)(storage/256u,static_cast<::std::size_t>(4096u));
        init.max_local_defined_functions=(::std::min)(code/32u,static_cast<::std::size_t>(65536u));
        init.max_local_defined_codes=init.max_local_defined_functions;
        init.max_local_defined_tables=init.max_imported_tables;init.max_local_defined_memories=init.max_imported_memories;
        init.max_local_defined_globals=(::std::min)(storage/256u,static_cast<::std::size_t>(65536u));
        init.max_local_defined_tags=(::std::min)(storage/256u,static_cast<::std::size_t>(4096u));
        // Imported globals and exception tags are linked to independently
        // rebuilt private providers. Charge the selected storage budget; zero
        // here would silently disable valid input despite available storage.
        init.max_imported_globals=init.max_local_defined_globals;
        init.max_imported_tags=init.max_local_defined_tags;
        init.max_local_defined_elements=(::std::min)(storage/128u,static_cast<::std::size_t>(65536u));
        init.max_local_defined_datas=(::std::min)(storage/4096u,static_cast<::std::size_t>(64u));
        if(value.max_value_stack_bytes<16u||value.max_control_frames==0u||value.max_call_frames==0u||
           value.max_table_elements==0u||value.max_total_segment_bytes==0u||init.max_imported_functions==0u||
           init.max_local_defined_functions==0u||init.max_local_defined_globals==0u||init.max_local_defined_tags==0u||
           init.max_local_defined_elements==0u||init.max_local_defined_datas==0u)return false;
        // No output mutation until all syntax/derivation checks succeeded.
        // configure_host_api repeats the Group's real actual limits admission.
        output=value;return true;
    }
    #if defined(UWVM_MODULE)
    extern "C++"
#else
    inline
#endif
    void wasi_threads_pretreatment(char8_t const* const*& current,char8_t const* const* end,
        ::uwvm2::utils::container::vector<::uwvm2::utils::cmdline::parameter_parsing_results>& parsed) noexcept
    {
        auto next=current+1u;
        auto const token=::uwvm2::utils::container::u8cstring_view{::fast_io::mnp::os_c_str(*current)};
        unsigned const arguments=token==u8"--debug-thread-history"?3u:6u;
        for(unsigned count{};count<arguments&&next!=end&&*next!=nullptr;++count,++next)
        {
            auto const text=::uwvm2::utils::container::u8cstring_view{::fast_io::mnp::os_c_str(*next)};
            // A following option stays an option; signed numeric input remains
            // an occupied argument for this callback to reject precisely.
            if(!text.empty()&&text.front_unchecked()==u8'-'&&
               (text.size()==1u||text.index_unchecked(1u)<u8'0'||text.index_unchecked(1u)>u8'9'))break;
            // Existing outer parser reserves argc slots before preprocessing;
            // append at most one record per consumed original argv token.
            parsed.emplace_back_unchecked(text,nullptr,::uwvm2::utils::cmdline::parameter_parsing_results_type::occupied_arg);
        }
        current=next;
    }
#if defined(UWVM_MODULE)
    extern "C++"
#else
    inline
#endif
    ::uwvm2::utils::cmdline::parameter_return_type debug_thread_history_callback(
        ::uwvm2::utils::cmdline::parameter_parsing_results*,
        ::uwvm2::utils::cmdline::parameter_parsing_results* current,
        ::uwvm2::utils::cmdline::parameter_parsing_results* end) noexcept
    {
        using kind=::uwvm2::utils::cmdline::parameter_parsing_results_type;
        using result=::uwvm2::utils::cmdline::parameter_return_type;
        auto next=current+1u;::std::size_t control_bytes{};
        bool valid=end-next>=3;
        if(valid)for(unsigned i{};i<3u;++i)valid&=next[i].type==kind::arg||next[i].type==kind::occupied_arg;
        valid=valid&&(next[0].str==u8"record"||next[0].str==u8"replay")&&!next[1].str.empty()&&wasi_threads_parse_positive(next[2].str,control_bytes);
        if(!valid)
        {
            ::fast_io::io::perrln(::uwvm2::uwvm::io::u8log_output,
                u8"uwvm: [error] --debug-thread-history requires record or replay, a host path, and a positive control storage budget in bytes.");
            return result::return_m1_imme;
        }
        debug_thread_history_mode=next[0].str==u8"record"?1u:2u;debug_thread_history_path.ptr=next[1].str.data();debug_thread_history_path.n=next[1].str.size();
        debug_thread_history_control_bytes=control_bytes;
        for(unsigned i{};i<3u;++i)next[i].type=kind::occupied_arg;
        return result::def;
    }
#if defined(UWVM_MODULE)
    extern "C++" UWVM_GNU_COLD
#else
    UWVM_GNU_COLD inline
#endif
    ::uwvm2::utils::cmdline::parameter_return_type wasi_threads_callback(
        [[maybe_unused]] ::uwvm2::utils::cmdline::parameter_parsing_results* begin,
        ::uwvm2::utils::cmdline::parameter_parsing_results* current,
        ::uwvm2::utils::cmdline::parameter_parsing_results* end) noexcept
    {
        using kind=::uwvm2::utils::cmdline::parameter_parsing_results_type;
        auto usage=[]() noexcept
        {::fast_io::io::perr(::uwvm2::uwvm::io::u8log_output,u8"uwvm: [error] --wasi-threads requires max-active/max-spawns (positive decimal or unlimited), followed by four positive finite byte capacities. The code capacity accepts CODE[:INSTRUCTIONS[:BLOCKS]][,relocations=N], with instructions in 1..",
            ::uwvm2::runtime::wasm_threads::threaded_llvm_module_limits::maximum_instructions,u8" and basic blocks in 1..",
            ::uwvm2::runtime::wasm_threads::threaded_llvm_module_limits::maximum_blocks,u8". The default relocation limit is ",
            ::uwvm2::runtime::wasm_threads::threaded_llvm_limits::default_relocations,u8". An explicit N must be positive. Above ",
            ::uwvm2::runtime::wasm_threads::threaded_llvm_limits::maximum_unreserved_relocations,u8" it requires at least ",
            ::uwvm2::runtime::wasm_threads::threaded_llvm_limits::bytes_per_relocation,u8" code bytes per requested relocation. Usage: ",
            ::uwvm2::utils::cmdline::print_usage(::uwvm2::uwvm::cmdline::params::wasi_threads),u8"\n\n");};
        ::std::array<::std::size_t,6> numbers{};auto next=current+1u;
        ::uwvm2::runtime::wasm_threads::threaded_llvm_limits llvm_limits{};
        for(::std::size_t i{};i<numbers.size();++i)
        {
            if(next==end||(next->type!=kind::arg&&next->type!=kind::occupied_arg))
            {usage();return ::uwvm2::utils::cmdline::parameter_return_type::return_m1_imme;}
            if(i<2u&&next->str==u8"unlimited") { numbers[i]=(::std::numeric_limits<::std::size_t>::max)(); }
            else if(i==4u)
            {
                if(!wasi_threads_parse_code_budget(next->str,numbers[i],llvm_limits))
                {usage();return ::uwvm2::utils::cmdline::parameter_return_type::return_m1_imme;}
            }
            else if(!wasi_threads_parse_positive(next->str,numbers[i]))
            {usage();return ::uwvm2::utils::cmdline::parameter_return_type::return_m1_imme;}
            ++next;
        }
        ::uwvm2::runtime::wasm_threads::threaded_profile_limits limits{};
        if(!wasi_threads_derive_limits(numbers,limits) ||
           !::uwvm2::runtime::lib::runtime_threaded_profile_complete_cli_limits_host_api(limits))
        {usage();return ::uwvm2::utils::cmdline::parameter_return_type::return_m1_imme;}
        // Exactly one actual cold Runtime policy publication. A parsed value,
        // caller bool or explicit CLI token alone grants no source/child lease.
        if(!::uwvm2::runtime::lib::runtime_threaded_profile_configure_cli_with_llvm_limits_host_api(limits,llvm_limits))
        {
            ::fast_io::io::perr(::uwvm2::uwvm::io::u8log_output,
                u8"uwvm: [error] Cannot configure WASI Threads limits for the actual quiescent Runtime.\n\n");
            return ::uwvm2::utils::cmdline::parameter_return_type::return_m1_imme;
        }
        for(auto p=current+1u;p!=next;++p)p->type=kind::occupied_arg;
        return ::uwvm2::utils::cmdline::parameter_return_type::def;
    }
#endif
}
#ifndef UWVM_MODULE
# include <uwvm2/uwvm/runtime/macro/pop_macros.h>
# include <uwvm2/utils/macro/pop_macros.h>
#endif
