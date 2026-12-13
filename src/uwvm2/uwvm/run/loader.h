/*************************************************************
 * UlteSoft WebAssembly Virtual Machine (Version 2)          *
 * Copyright (c) 2025-present UlteSoft. All rights reserved. *
 * Licensed under the APL-2.0 License (see LICENSE file).    *
 *************************************************************/

/**
 * @author      MacroModel
 * @version     2.0.0
 * @date        2025-03-27
 * @copyright   APL-2.0 License
 */

/****************************************
 *  _   _ __        ____     __ __  __  *
 * | | | |\ \      / /\ \   / /|  \/  | *
 * | | | | \ \ /\ / /  \ \ / / | |\/| | *
 * | |_| |  \ V  V /    \ V /  | |  | | *
 *  \___/    \_/\_/      \_/   |_|  |_| *
 *                                      *
 ****************************************/

#pragma once

#ifndef UWVM_MODULE
// std
# include <cstddef>
# include <cstdint>
# include <type_traits>
# include <utility>
// macro
# include <uwvm2/utils/macro/push_macros.h>
# include <uwvm2/uwvm/utils/ansies/uwvm_color_push_macro.h>
# ifndef UWVM_DISABLE_LOCAL_IMPORTED_WASIP1
#  include <uwvm2/imported/wasi/wasip1/feature/feature_push_macro.h>  // wasip1
# endif
// import
# include <fast_io.h>
# include <uwvm2/utils/ansies/impl.h>
# include <uwvm2/utils/container/impl.h>  // Direct dependency, matching loader.cppm.
# include <uwvm2/utils/debug/impl.h>
# include <uwvm2/utils/madvise/impl.h>
# include <uwvm2/utils/thread/impl.h>
# include <uwvm2/parser/wasm/base/impl.h>
# include <uwvm2/parser/wasm/concepts/impl.h>
# include <uwvm2/parser/wasm/standard/impl.h>
# include <uwvm2/parser/wasm/binfmt/base/impl.h>
# include <uwvm2/uwvm/io/impl.h>
# include <uwvm2/uwvm/utils/ansies/impl.h>
# include <uwvm2/uwvm/utils/memory/impl.h>
# include <uwvm2/uwvm/cmdline/impl.h>
# include <uwvm2/uwvm/wasm/impl.h>
# include <uwvm2/extension/memtag/instruction.h>
# include <uwvm2/uwvm/imported/wasi/wasip1/impl.h>
# include <uwvm2/uwvm/runtime/storage/builtin_wasip1_loader.h>
# include <uwvm2/runtime/lib/uwvm_runtime_threaded_profile_api.h>
# if UWVM2_HAS_THREADED_PROFILE_HOST_API
#  include <uwvm2/uwvm/runtime/storage/threaded_builtin_loader.h>
#  include <uwvm2/uwvm/imported/wasi/threads/local_imported.h>
# endif
# if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2)
#  include <uwvm2/uwvm/imported/ros/host.h>
# endif
# if defined(UWVM_IMPORT_ROSV2)
#  include <uwvm2/uwvm/imported/scene/host.h>
# endif
# include "retval.h"
#endif

#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif

UWVM_MODULE_EXPORT namespace uwvm2::uwvm::run
{
#ifndef UWVM_DISABLE_LOCAL_IMPORTED_WASIP1
# if defined(UWVM_IMPORT_WASI_WASIP1)
    namespace details
    {
        [[nodiscard]] inline constexpr bool
            validate_wasip1_group_binding_for_loaded_module(::uwvm2::uwvm::imported::wasi::wasip1::storage::wasip1_module_target_kind_t target_kind,
                                                            ::uwvm2::utils::container::u8string_view module_name) noexcept
        {
            using namespace ::uwvm2::uwvm::imported::wasi::wasip1::storage;

            // Command-line parsing rejects ordinary overlap between
            // `--wasip1-single-create <module>` and
            // `--wasip1-group-add-module <group> <module>`. Recheck after module
            // loading because names may also come from explicit native preload-DL
            // metadata; if the same loaded module resolves to two different
            // states, runtime cannot choose a policy safely.
            auto const anonymous_group_index{find_wasip1_anonymous_module_group_index(target_kind, module_name)};
            auto const named_group_index{find_named_wasip1_module_group_index(module_name)};
            if(anonymous_group_index == invalid_wasip1_group_index || named_group_index == invalid_wasip1_group_index ||
               anonymous_group_index == named_group_index) [[likely]]
            {
                return true;
            }

            ::fast_io::io::perr(::uwvm2::uwvm::io::u8log_output,
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                u8"uwvm: ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RED),
                                u8"[error] ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"Module \"",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_CYAN),
                                module_name,
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"\" is bound to more than one WASI Preview 1 group.\n\n",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL));
            return false;
        }

        [[nodiscard]] inline constexpr bool validate_loaded_wasip1_group_bindings() noexcept
        {
            using target_kind = ::uwvm2::uwvm::imported::wasi::wasip1::storage::wasip1_module_target_kind_t;

            // Validate every loaded module namespace that can make WASI calls.
            // The same module name table is used later for target environment
            // dispatch, so this is the last chance to report ambiguous bindings
            // before runtime state is initialized.
            if(!::uwvm2::uwvm::wasm::storage::active_execute_wasm().module_name.empty())
            {
                if(!validate_wasip1_group_binding_for_loaded_module(target_kind::main_wasm, ::uwvm2::uwvm::wasm::storage::active_execute_wasm().module_name))
                    [[unlikely]]
                {
                    return false;
                }
            }

            for(auto const& preload_module: ::uwvm2::uwvm::wasm::storage::active_preloaded_wasm())
            {
                if(!validate_wasip1_group_binding_for_loaded_module(target_kind::preload_wasm, preload_module.module_name)) [[unlikely]] { return false; }
            }

#  if defined(UWVM_SUPPORT_PRELOAD_DL)
            for(auto const& preload_dl: ::uwvm2::uwvm::wasm::storage::preloaded_dl)
            {
                if(!validate_wasip1_group_binding_for_loaded_module(target_kind::preloaded_dl, preload_dl.module_name)) [[unlikely]] { return false; }
            }
#  endif


            return true;
        }
    }  // namespace details
# endif
#endif

    inline constexpr int load_exec_wasm_module() noexcept
    {
        // A prepared owned source must be replaced through the drained native
        // API, never reparsed in place after initializer pointers escaped.
        if(::uwvm2::uwvm::wasm::storage::details::selected_execute_wasm_initialized)
        { return static_cast<int>(::uwvm2::uwvm::run::retval::parameter_error); }
        // The wasm preload has been fully parsed
        // The dl preload has been fully registered

        if(!::uwvm2::uwvm::cmdline::wasm_file_ppos) [[unlikely]]
        {
            ::fast_io::io::perr(::uwvm2::uwvm::io::u8log_output,
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                // 1
                                u8"uwvm: ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RED),
                                u8"[error] ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"No execution of WASM files.\n"
                                // 2
                                u8"uwvm: ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_GREEN),
                                u8"[info]  ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"Try \"",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                u8"uwvm ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_GREEN),
                                u8"--help",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"\" for more information.\n\n",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL));
            return static_cast<int>(::uwvm2::uwvm::run::retval::load_main_module_error);
        }

        // get main module path
        auto const module_file_name{::uwvm2::uwvm::cmdline::wasm_file_ppos->str};

        // load main module
        auto const load_wasm_file_rtl{::uwvm2::uwvm::wasm::loader::load_wasm_file(::uwvm2::uwvm::wasm::storage::active_execute_wasm(),
                                                                                  module_file_name,
                                                                                  ::uwvm2::uwvm::wasm::storage::active_execute_wasm().module_name,
                                                                                  ::uwvm2::uwvm::wasm::storage::wasm_parameter)};

        if(load_wasm_file_rtl != ::uwvm2::uwvm::wasm::loader::load_wasm_file_rtl::ok) [[unlikely]]
        {
            return static_cast<int>(::uwvm2::uwvm::run::retval::load_main_module_error);
        }

        return static_cast<int>(::uwvm2::uwvm::run::retval::ok);
    }

    namespace details
    {
        [[nodiscard]] inline constexpr bool validate_wasm_module_policy_targets() noexcept
        {
            namespace policy = ::uwvm2::uwvm::wasm::storage::module_policy;
            namespace files = ::uwvm2::uwvm::wasm::storage;
            using file_type = ::uwvm2::uwvm::wasm::type::wasm_file_t;
            auto find_silent = [](policy::owned_name const& key) noexcept -> file_type const*
            {
                policy::name_view const name{key.data(), key.size()};
                if(files::active_execute_wasm().module_name == name) { return &files::active_execute_wasm(); }
                for(auto const& file : files::active_preloaded_wasm()) { if(file.module_name == name) { return &file; } }
                return nullptr;
            };
            auto find = [&](policy::owned_name const& key) noexcept -> file_type const*
            {
                if(auto const* file{find_silent(key)}; file != nullptr) { return file; }
                ::fast_io::io::perrln(::uwvm2::uwvm::io::u8log_output, u8"uwvm: [error] Unknown Wasm policy module: ", key);
                return nullptr;
            };
#ifdef UWVM_UTILS_HAS_FAST_IO_NATIVE_THREAD
            ::std::size_t max_compile_threads{::uwvm2::utils::thread::hardware_concurrency()};
            if(max_compile_threads == 0uz) [[unlikely]] { max_compile_threads = 1uz; }
#else
            constexpr ::std::size_t max_compile_threads{1uz};
#endif
            auto check_compile_threads = [&](policy::layer const& layer, policy::name_view scope_name) noexcept -> bool
            {
                if(!layer.translation.compile_threads_policy ||
                   *layer.translation.compile_threads_policy != ::uwvm2::uwvm::runtime::runtime_mode::runtime_compile_threads_policy_t::numeric)
                { return true; }
                auto const requested{layer.translation.compile_threads_count};
                if(requested >= 0 && !layer.translation.compile_threads_max_offset) { return true; }
                using threads_unsigned = ::std::make_unsigned_t<::uwvm2::uwvm::runtime::runtime_mode::runtime_compile_threads_type>;
                auto const requested_abs{static_cast<threads_unsigned>(0u) - static_cast<threads_unsigned>(requested)};
                if(requested_abs > static_cast<threads_unsigned>(max_compile_threads))
                {
                    ::fast_io::io::perrln(::uwvm2::uwvm::io::u8log_output,
                        u8"uwvm: [error] Invalid negative runtime.compile-threads setting in ", scope_name,
                        u8" (requested=", requested, u8", detected-max=", max_compile_threads, u8").");
                    return false;
                }
                return true;
            };
            if(!check_compile_threads(policy::global, u8"global scope")) { return false; }
            for(auto const& [name, group] : policy::groups)
            {
                if(!group.has_settings)
                {
                    ::fast_io::io::perrln(::uwvm2::uwvm::io::u8log_output, u8"uwvm: [error] Wasm policy group has no settings: ", name);
                    return false;
                }
                if(!group.has_members)
                {
                    ::fast_io::io::perrln(::uwvm2::uwvm::io::u8log_output, u8"uwvm: [error] Wasm policy group has no members: ", name);
                    return false;
                }
                if(!check_compile_threads(group.settings, policy::name_view{name.data(), name.size()})) { return false; }
            }
            for(auto const& [name, single] : policy::singles)
            {
                if(!check_compile_threads(single, policy::name_view{name.data(), name.size()})) { return false; }
            }
            for(auto const& entry : policy::global_modules) { if(!find(entry.first)) { return false; } }
            for(auto const& entry : policy::singles) { if(!find(entry.first)) { return false; } }
            for(auto const& entry : policy::membership) { if(!find(entry.first)) { return false; } }
            auto local_memories = []<::uwvm2::parser::wasm::concepts::wasm_feature... Fs>(file_type const& file,
                ::uwvm2::utils::container::tuple<Fs...>) noexcept -> auto const&
            {
                using memory_section = ::uwvm2::parser::wasm::standard::wasm1::features::memory_section_storage_t<Fs...>;
                return ::uwvm2::parser::wasm::concepts::operation::get_first_type_in_tuple<memory_section>(
                    file.wasm_module_storage.wasm_binfmt_ver1_storage.sections).memories;
            };
            auto imported_memories = []<::uwvm2::parser::wasm::concepts::wasm_feature... Fs>(file_type const& file,
                ::uwvm2::utils::container::tuple<Fs...>) noexcept -> auto const&
            {
                using import_section = ::uwvm2::parser::wasm::standard::wasm1::features::import_section_storage_t<Fs...>;
                return ::uwvm2::parser::wasm::concepts::operation::get_first_type_in_tuple<import_section>(
                    file.wasm_module_storage.wasm_binfmt_ver1_storage.sections).importdesc.index_unchecked(2uz);
            };
            for(auto const& [name, owners] : policy::owner_backends)
            {
                auto const* file{find(name)};
                if(file == nullptr || file->binfmt_ver != 1u) { return false; }
                auto const& memories{local_memories(*file, ::uwvm2::uwvm::wasm::feature::all_features)};
                for(auto const& [index, backend] : owners)
                {
                    static_cast<void>(backend);
                    if(index < memories.size() && ::uwvm2::extension::memtag::is_tagged_memory(memories.index_unchecked(index))) { continue; }
                    ::fast_io::io::perrln(::uwvm2::uwvm::io::u8log_output,
                        u8"uwvm: [error] Tag backend requires a local WasmMTE memory: ", name, u8" [", index, u8"]");
                    return false;
                }
            }
            for(auto const& [name, backends] : policy::memory_backends)
            {
                auto const* file{find(name)};
                if(file == nullptr || file->binfmt_ver != 1u) { return false; }
                auto const& imports{imported_memories(*file, ::uwvm2::uwvm::wasm::feature::all_features)};
                auto const& locals{local_memories(*file, ::uwvm2::uwvm::wasm::feature::all_features)};
                auto const owner_it{policy::owner_backends.find(name)};
                for(auto const& [index, backend] : backends)
                {
                    static_cast<void>(backend);
                    if(index < imports.size())
                    {
                        ::fast_io::io::perrln(::uwvm2::uwvm::io::u8log_output,
                            u8"uwvm: [error] Tag backend requires a locally defined WasmMTE memory (imported memory index cannot own backing storage): ",
                            name, u8" [", index, u8"]");
                        return false;
                    }
                    auto const local_idx{index - imports.size()};
                    if(local_idx >= locals.size() || !::uwvm2::extension::memtag::is_tagged_memory(locals.index_unchecked(local_idx)))
                    {
                        ::fast_io::io::perrln(::uwvm2::uwvm::io::u8log_output,
                            u8"uwvm: [error] Tag backend requires a local WasmMTE memory: ", name, u8" [", index, u8"]");
                        return false;
                    }
                    if(owner_it != policy::owner_backends.end() && owner_it->second.contains(local_idx))
                    {
                        ::fast_io::io::perrln(::uwvm2::uwvm::io::u8log_output,
                            u8"uwvm: [error] Duplicate Wasm memory tag backend for module ", name,
                            u8", memory [", index, u8"] (local definition [", local_idx, u8"]).");
                        return false;
                    }
                }
            }
            for(auto const& [name, modes] : policy::memory_modes)
            {
                auto const* file{find(name)};
                if(file == nullptr || file->binfmt_ver != 1u) { return false; }
                auto const& imports{imported_memories(*file, ::uwvm2::uwvm::wasm::feature::all_features)};
                auto const& locals{local_memories(*file, ::uwvm2::uwvm::wasm::feature::all_features)};
                for(auto const& [index, mode] : modes)
                {
                    static_cast<void>(mode);
                    if(index < imports.size())
                    {
                        auto const* imp{imports.index_unchecked(index)};
                        if(imp != nullptr && ::uwvm2::extension::memtag::is_tagged_memory(imp->imports.storage.memory)) { continue; }
                    }
                    else if(index - imports.size() < locals.size() &&
                            ::uwvm2::extension::memtag::is_tagged_memory(locals.index_unchecked(index - imports.size())))
                    { continue; }
                    ::fast_io::io::perrln(::uwvm2::uwvm::io::u8log_output,
                        u8"uwvm: [error] Wasm memory tag policy requires a WasmMTE memory: ", name, u8" [", index, u8"]");
                    return false;
                }
            }
            auto report_bad_local_memory = [](
                ::uwvm2::utils::container::u8string const& name,
                ::std::size_t index,
                ::std::size_t local_count,
                ::std::size_t import_count,
                ::uwvm2::utils::container::u8string_view import_reason) noexcept
            {
                using sv = ::uwvm2::utils::container::u8string_view;
                auto const prefix{
                    local_count == 0uz
                        ? sv{u8"uwvm: [error] Unknown local memory definition (module defines none): "}
                        : (index < import_count
                            ? import_reason
                            : sv{u8"uwvm: [error] Unknown local memory definition (out-of-range memory index): "})};
                ::fast_io::io::perrln(::uwvm2::uwvm::io::u8log_output, prefix, name, u8" [", index, u8"]");
            };
            for(auto const& [name, limits] : policy::memory_page_limits)
            {
                auto const* file{find(name)};
                if(file == nullptr || file->binfmt_ver != 1u) { return false; }
                auto const& imports{imported_memories(*file, ::uwvm2::uwvm::wasm::feature::all_features)};
                auto const& locals{local_memories(*file, ::uwvm2::uwvm::wasm::feature::all_features)};
                auto const* cfg{files::find_configured_module_memory_limit_const(policy::name_view{name.data(), name.size()})};
                for(auto const& [index, pages] : limits)
                {
                    static_cast<void>(pages);
                    if(index < imports.size() || index - imports.size() >= locals.size())
                    {
                        report_bad_local_memory(
                            name, index, locals.size(), imports.size(),
                            u8"uwvm: [error] runtime.memory-pages requires a locally defined memory index: ");
                        return false;
                    }
                    auto const local_idx{index - imports.size()};
                    if(cfg != nullptr && cfg->local_defined_memory_limits.contains(local_idx))
                    {
                        ::fast_io::io::perrln(::uwvm2::uwvm::io::u8log_output,
                            u8"uwvm: [error] Duplicate memory page policy for module ", name,
                            u8", memory [", index, u8"] (local definition [", local_idx, u8"]).");
                        return false;
                    }
                }
            }
            for(auto const& [name, reservations] : policy::memory_reservations)
            {
                auto const* file{find(name)};
                if(file == nullptr || file->binfmt_ver != 1u) { return false; }
                auto const& imports{imported_memories(*file, ::uwvm2::uwvm::wasm::feature::all_features)};
                auto const& locals{local_memories(*file, ::uwvm2::uwvm::wasm::feature::all_features)};
                auto const* cfg{files::find_configured_module_memory_limit_const(policy::name_view{name.data(), name.size()})};
                for(auto const& [index, bytes] : reservations)
                {
                    static_cast<void>(bytes);
                    if(index < imports.size() || index - imports.size() >= locals.size())
                    {
                        report_bad_local_memory(
                            name, index, locals.size(), imports.size(),
                            u8"uwvm: [error] runtime.memory-reservation-bytes requires a locally defined memory index: ");
                        return false;
                    }
                    auto const local_idx{index - imports.size()};
                    if(cfg != nullptr && cfg->local_defined_mmap_reservations.contains(local_idx))
                    {
                        ::fast_io::io::perrln(::uwvm2::uwvm::io::u8log_output,
                            u8"uwvm: [error] Duplicate memory reservation policy for module ", name,
                            u8", memory [", index, u8"] (local definition [", local_idx, u8"]).");
                        return false;
                    }
                }
            }
            for(auto const& [name, limits] : files::configured_module_memory_limit)
            {
                auto const* file{find(name)};
                if(file == nullptr || file->binfmt_ver != 1u) { return false; }
                auto const count{local_memories(*file, ::uwvm2::uwvm::wasm::feature::all_features).size()};
                auto valid_indices = [&](auto const& settings) noexcept
                {
                    for(auto const& entry : settings)
                    {
                        if(entry.first < count) { continue; }
                        ::fast_io::io::perrln(::uwvm2::uwvm::io::u8log_output,
                            u8"uwvm: [error] Unknown local memory definition: ", name, u8" [", entry.first, u8"]");
                        return false;
                    }
                    return true;
                };
                if(!valid_indices(limits.local_defined_memory_limits) || !valid_indices(limits.local_defined_mmap_reservations)) { return false; }
            }
            return true;
        }

        /// @brief Test whether a parsed Wasm file needs a built-in namespace.
        /// @details Apply the same target-specific import rewrites as the
        /// dependency checker. Selection only registers an implementation;
        /// the existing per-module ROS policy still authorizes every call.
        [[nodiscard]] inline constexpr bool loaded_file_imports_namespace(
            ::uwvm2::uwvm::wasm::type::wasm_file_t const& file,
            ::uwvm2::utils::container::u8string_view requested) noexcept
        {
            if(file.binfmt_ver != 1u) { return false; }
            auto const& module{file.wasm_module_storage.wasm_binfmt_ver1_storage};
            auto get_imports{[&module]<::uwvm2::parser::wasm::concepts::wasm_feature... Fs>(
                ::uwvm2::utils::container::tuple<Fs...>) constexpr noexcept -> decltype(auto)
            {
                return ::uwvm2::parser::wasm::concepts::operation::get_first_type_in_tuple<
                    ::uwvm2::parser::wasm::standard::wasm1::features::import_section_storage_t<Fs...>>(module.sections);
            }};
            auto const& imports{get_imports(::uwvm2::uwvm::wasm::feature::all_features)};
            for(auto const& entry: imports.imports)
            {
                auto name{entry.module_name};
                if(auto const* rewrite{::uwvm2::uwvm::wasm::storage::find_configured_import_reset_const(
                    file.module_name, name, entry.extern_name)}; rewrite != nullptr)
                {
                    name = ::uwvm2::utils::container::u8string_view{
                        rewrite->new_import_module_name.data(), rewrite->new_import_module_name.size()};
                }
                if(name == requested) { return true; }
            }
            return false;
        }

        /// @brief Include both the executable and every parsed Wasm preload.
        /// @details Unused ROS providers are not inserted into the finalized
        /// native-provider census. In particular, a ROS-enabled VM can retain
        /// the ordinary cache admission rules for a pure or WASI-only guest.
        [[nodiscard]] inline constexpr bool loaded_wasm_imports_namespace(
            ::uwvm2::utils::container::u8string_view requested) noexcept
        {
            if(loaded_file_imports_namespace(::uwvm2::uwvm::wasm::storage::active_execute_wasm(), requested)) { return true; }
            for(auto const& file: ::uwvm2::uwvm::wasm::storage::active_preloaded_wasm())
            {
                if(loaded_file_imports_namespace(file, requested)) { return true; }
            }
            return false;
        }
    }

    inline constexpr int load_local_modules(bool preserve_host_state = false, [[maybe_unused]] bool initialize_host_resources = true) noexcept
    {
        if(!details::validate_wasm_module_policy_targets()) { return static_cast<int>(retval::parameter_error); }
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
        // An atomic host policy snapshot chooses namespace construction only.
        // Exposure also works without a private execution profile. In that
        // case the concrete ordinary entry diagnoses refusal and creates no
        // thread. Actual Group/ChildLease/source checks decide every real spawn.
        bool const threaded_requested{::uwvm2::runtime::lib::runtime_threaded_profile_builtin_requested_host_api()};
        if((threaded_requested || details::loaded_wasm_imports_namespace(u8"wasi")) &&
           !::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(
            ::uwvm2::uwvm::imported::wasi::threads::local_imported_module))
        { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
#endif
        // The trusted DEV fresh-world path retains existing host environments.
        // No physical ROS provider may be re-created under that WASI-only path.
        if(preserve_host_state)
        {
#if defined(UWVM_IMPORT_ROS1)
            if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::ros1_local_imported_module.module_name) ||
               details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::ros1_client_local_imported_module.module_name))
            { return static_cast<int>(retval::load_local_modules_error); }
#endif
#if defined(UWVM_IMPORT_ROS2)
            if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::portable_robot_local_imported_module.module_name) ||
               details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::ros2_local_imported_module.module_name) ||
               details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::ros2_client_local_imported_module.module_name) ||
               details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::ros2_rmw_local_imported_module.module_name) ||
               details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::ros2_rmw_subscription_local_imported_module.module_name) ||
               details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::ros2_rmw_service_local_imported_module.module_name))
            { return static_cast<int>(retval::load_local_modules_error); }
#endif
        }
#if defined(UWVM_IMPORT_ROSV2)
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::agibot_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::agibot_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_agibot())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::agilex_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::agilex_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_agilex())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::booster_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::booster_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_booster())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::boston_dynamics_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::boston_dynamics_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_boston_dynamics())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::clearpath_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::clearpath_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_clearpath())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::deep_robotics_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::deep_robotics_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_deep_robotics())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::dobot_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::dobot_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_dobot())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::doosan_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::doosan_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_doosan())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::elephant_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::elephant_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_elephant())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::fanuc_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::fanuc_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_fanuc())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::flexiv_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::flexiv_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_flexiv())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::fourier_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::fourier_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_fourier())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::franka_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::franka_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_franka())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::hello_robot_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::hello_robot_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_hello_robot())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::kinova_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::kinova_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_kinova())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::kuka_imported_module.module_name))
        {
            // Both the metadata query and value transforms operate without opening providers.
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::kuka_imported_module))
                {return static_cast<int>(retval::load_local_modules_error);}
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_kuka())
            {return static_cast<int>(retval::load_local_modules_error);}
        }
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
# define UWVM_LOAD_EXT_PLATFORM(Ident) \
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::Ident##_ext_imported_module.module_name)) \
        { \
            if(threaded_requested) \
            { \
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::Ident##_ext_imported_module)) \
                {return static_cast<int>(retval::load_local_modules_error);} \
            } \
            else if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_##Ident##_ext()) \
            {return static_cast<int>(retval::load_local_modules_error);} \
        }
#else
# define UWVM_LOAD_EXT_PLATFORM(Ident) \
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::Ident##_ext_imported_module.module_name)) \
        { \
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append_##Ident##_ext()) \
            {return static_cast<int>(retval::load_local_modules_error);} \
        }
#endif
        UWVM_LOAD_EXT_PLATFORM(abb)
        UWVM_LOAD_EXT_PLATFORM(leju)
        UWVM_LOAD_EXT_PLATFORM(limx)
        UWVM_LOAD_EXT_PLATFORM(nvidia)
        UWVM_LOAD_EXT_PLATFORM(nvidia_groot)
        UWVM_LOAD_EXT_PLATFORM(nvidia_isaac_ros)
        UWVM_LOAD_EXT_PLATFORM(nvidia_isaac_sim)
        UWVM_LOAD_EXT_PLATFORM(pal)
        UWVM_LOAD_EXT_PLATFORM(realman)
        UWVM_LOAD_EXT_PLATFORM(robotis)
        UWVM_LOAD_EXT_PLATFORM(ros)
        UWVM_LOAD_EXT_PLATFORM(ros1)
        UWVM_LOAD_EXT_PLATFORM(ros2)
        UWVM_LOAD_EXT_PLATFORM(trossen)
        UWVM_LOAD_EXT_PLATFORM(ubtech)
        UWVM_LOAD_EXT_PLATFORM(ufactory)
        UWVM_LOAD_EXT_PLATFORM(unitree)
        UWVM_LOAD_EXT_PLATFORM(universal_robots)
        UWVM_LOAD_EXT_PLATFORM(wasi)
        UWVM_LOAD_EXT_PLATFORM(yaskawa)
#undef UWVM_LOAD_EXT_PLATFORM
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::scene::local_imported_module.module_name))
        {
            // Scene inspection stays inert even in builds without legacy
            // zero-host defaults. A metadata-only loader request cannot pin,
            // read or seal any deployment source, regardless of input validity.
            bool const scene_initialize{initialize_host_resources &&
                ::uwvm2::uwvm::wasm::storage::execute_wasm_mode != ::uwvm2::uwvm::wasm::base::mode::validation &&
                ::uwvm2::uwvm::wasm::storage::execute_wasm_mode != ::uwvm2::uwvm::wasm::base::mode::section_details};
            if((preserve_host_state && initialize_host_resources) || ::uwvm2::uwvm::imported::scene::prepare(scene_initialize)!=::uwvm2::imported::ros::scene::error::success)
            { return static_cast<int>(retval::load_local_modules_error); }
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::scene::local_imported_module))
                { return static_cast<int>(retval::load_local_modules_error); }
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::scene::sealed_loader_factory::append())
            { return static_cast<int>(retval::load_local_modules_error); }
        }
#endif
        // Register only namespaces referenced by a loaded Wasm import. A
        // dependency and runtime gates independently check target enable.
#if defined(UWVM_IMPORT_ROS1)
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::ros1_local_imported_module.module_name))
        {
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::ros::ros1_local_imported_module))
                { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
            }
            else
#endif
            {
                if(!::uwvm2::uwvm::imported::ros::append_sealed_ros_builtin(::uwvm2::uwvm::imported::ros::ros1_local_imported_module))
                { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
            }
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::ros1_client_local_imported_module.module_name))
        {
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::ros::ros1_client_local_imported_module))
                { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
            }
            else
#endif
            {
                if(!::uwvm2::uwvm::imported::ros::append_sealed_ros_builtin(::uwvm2::uwvm::imported::ros::ros1_client_local_imported_module))
                { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
            }
        }
#endif
#if defined(UWVM_IMPORT_ROS2)
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::portable_robot_local_imported_module.module_name))
        {
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::ros::portable_robot_local_imported_module))
                { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
            }
            else
#endif
            if(!::uwvm2::uwvm::imported::ros::append_sealed_ros_builtin(::uwvm2::uwvm::imported::ros::portable_robot_local_imported_module))
            { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::ros2_local_imported_module.module_name))
        {
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::ros::ros2_local_imported_module))
                { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
            }
            else
#endif
            {
                if(!::uwvm2::uwvm::imported::ros::append_sealed_ros_builtin(::uwvm2::uwvm::imported::ros::ros2_local_imported_module))
                { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
            }
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::ros2_client_local_imported_module.module_name))
        {
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::ros::ros2_client_local_imported_module))
                { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
            }
            else
#endif
            {
                if(!::uwvm2::uwvm::imported::ros::append_sealed_ros_builtin(::uwvm2::uwvm::imported::ros::ros2_client_local_imported_module))
                { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
            }
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::ros2_rmw_local_imported_module.module_name))
        {
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::ros::ros2_rmw_local_imported_module))
                { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
            }
            else
#endif
            {
                if(!::uwvm2::uwvm::imported::ros::append_sealed_ros_builtin(::uwvm2::uwvm::imported::ros::ros2_rmw_local_imported_module))
                { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
            }
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::ros2_rmw_subscription_local_imported_module.module_name))
        {
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::ros::ros2_rmw_subscription_local_imported_module))
                { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
            }
            else
#endif
            {
                if(!::uwvm2::uwvm::imported::ros::append_sealed_ros_builtin(::uwvm2::uwvm::imported::ros::ros2_rmw_subscription_local_imported_module))
                { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
            }
        }
        if(details::loaded_wasm_imports_namespace(::uwvm2::uwvm::imported::ros::ros2_rmw_service_local_imported_module.module_name))
        {
#if UWVM2_HAS_THREADED_PROFILE_HOST_API
            if(threaded_requested)
            {
                if(!::uwvm2::uwvm::runtime::full::threaded_builtin_loader::append(::uwvm2::uwvm::imported::ros::ros2_rmw_service_local_imported_module))
                { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
            }
            else
#endif
            {
                if(!::uwvm2::uwvm::imported::ros::append_sealed_ros_builtin(::uwvm2::uwvm::imported::ros::ros2_rmw_service_local_imported_module))
                { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
            }
        }
#endif
        // preload abi

#ifndef UWVM_DISABLE_LOCAL_IMPORTED_WASIP1
# if defined(UWVM_IMPORT_WASI_WASIP1)
        // WASI local import handling has two separate questions:
        //
        // 1. Do we need initialized WASI environments? Yes if the global module
        //    is enabled, host APIs are exposed, or any target override exists.
        // 2. Do we need to load the built-in `wasi_snapshot_preview1` module?
        //    Yes only if at least one loaded Wasm module can actually see that
        //    import after target-local enable/disable overrides are applied.
        auto const need_wasip1_environment{::uwvm2::uwvm::wasm::storage::local_preload_wasip1 || ::uwvm2::uwvm::wasm::storage::preload_expose_wasip1_host_api ||
                                           ::uwvm2::uwvm::imported::wasi::wasip1::storage::has_any_configured_wasip1_module_override()};

        // Resolve import visibility exactly like the dependency checker and
        // runtime linker. A target-local enable/disable setting takes priority
        // over the global `--wasip1-global-disable` / default enabled state.
        auto const wasip1_import_visible_for_loaded_wasm{
            [](::uwvm2::uwvm::imported::wasi::wasip1::storage::wasip1_module_target_kind_t target_kind,
               ::uwvm2::utils::container::u8string_view module_name) constexpr noexcept -> bool
            {
                if(auto const state{::uwvm2::uwvm::imported::wasi::wasip1::storage::find_wasip1_module_override_const(target_kind, module_name)};
                   state != nullptr && state->enabled_is_set) [[unlikely]]
                {
                    return state->enabled;
                }
                return ::uwvm2::uwvm::wasm::storage::local_preload_wasip1;
            }};

        // If the global WASI import is disabled, still load the local imported
        // module when a loaded executable/preload Wasm module has a target-local
        // enable override. Without this pass, target enable could initialize an
        // environment but still fail dependency resolution due to a missing
        // local import provider.
        bool need_wasip1_local_imported_module{::uwvm2::uwvm::wasm::storage::local_preload_wasip1};
        if(!need_wasip1_local_imported_module)
        {
            using target_kind = ::uwvm2::uwvm::imported::wasi::wasip1::storage::wasip1_module_target_kind_t;

            if(!::uwvm2::uwvm::wasm::storage::active_execute_wasm().module_name.empty())
            {
                need_wasip1_local_imported_module =
                    wasip1_import_visible_for_loaded_wasm(target_kind::main_wasm, ::uwvm2::uwvm::wasm::storage::active_execute_wasm().module_name);
            }

            if(!need_wasip1_local_imported_module)
            {
                for(auto const& preload_module: ::uwvm2::uwvm::wasm::storage::active_preloaded_wasm())
                {
                    if(wasip1_import_visible_for_loaded_wasm(target_kind::preload_wasm, preload_module.module_name)) [[unlikely]]
                    {
                        need_wasip1_local_imported_module = true;
                        break;
                    }
                }
            }
        }

        if(need_wasip1_environment)
        {
            // verbose
            if(::uwvm2::uwvm::io::show_verbose) [[unlikely]]
            {
                ::fast_io::io::perr(::uwvm2::uwvm::io::u8log_output,
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                    u8"uwvm: ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_GREEN),
                                    u8"[info]  ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                    u8"Initialize WASI-Preview1 environment. ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_GREEN),
                                    u8"[",
                                    ::uwvm2::uwvm::io::get_local_realtime(),
                                    u8"] ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_ORANGE),
                                    u8"(verbose)\n",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL));
            }

            if(!details::validate_loaded_wasip1_group_bindings()) [[unlikely]]
            {
                return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error);
            }

            if(!preserve_host_state && initialize_host_resources)
            {
                // First launch only: rebuilding guest objects must not restore closed
                // descriptors, widened rights, reset file offsets, or refill quotas.
                if(!::uwvm2::uwvm::imported::wasi::wasip1::storage::init_wasip1_environment(::uwvm2::uwvm::imported::wasi::wasip1::storage::default_wasip1_env))
                    [[unlikely]]
                {
                    return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error);
                }

                for(auto& group_state: ::uwvm2::uwvm::imported::wasi::wasip1::storage::configured_wasip1_groups)
                {
                    // A configured WASI target must always receive an initialized
                    // environment, even when it only exists to bind a module to a
                    // single/group target and has no explicit overrides. Runtime
                    // dispatch switches imported WASI calls to the target env when
                    // a binding exists; leaving that env default-constructed would
                    // drop inherited argv/env/fd state such as the `--run` argv.
                    if(!::uwvm2::uwvm::imported::wasi::wasip1::storage::init_wasip1_environment(group_state)) [[unlikely]]
                    {
                        return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error);
                    }
                }
            } // first-launch host environment initialization
        }

        if(need_wasip1_local_imported_module)
        {
            // verbose
            if(::uwvm2::uwvm::io::show_verbose) [[unlikely]]
            {
                ::fast_io::io::perr(::uwvm2::uwvm::io::u8log_output,
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                    u8"uwvm: ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_GREEN),
                                    u8"[info]  ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                    u8"Loading local module \"",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                    u8"WASI-Preview1",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                    u8"\". ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_GREEN),
                                    u8"[",
                                    ::uwvm2::uwvm::io::get_local_realtime(),
                                    u8"] ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_ORANGE),
                                    u8"(verbose)\n",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL));
            }

# if defined(UWVM_CPP_EXCEPTIONS)
            // Cold native loader only: the helper performs that same concrete
            // builtin insertion, then records provenance for an immutable
            // debugger source. Existing WASIp1 implementations/call IR/IO and
            // non-debug mapped sources are unchanged.
            if(!::uwvm2::uwvm::runtime::full::builtin_wasip1_loader_identity::append_actual_builtin_for_native_loader())
            { return static_cast<int>(::uwvm2::uwvm::run::retval::load_local_modules_error); }
# else
            // ABI selection is a host startup policy in no-EH builds too.
#  if defined(UWVM_ROS_ZERO_HOST_DEFAULTS) && defined(__linux__) && defined(UWVM_IMPORT_WASI_WASIP1_SUPPORT_SOCKET)
            if(::uwvm2::uwvm::imported::wasi::wasip1::storage::wasip1_wasix_socket_abi)
                ::uwvm2::uwvm::wasm::storage::preload_local_imported.emplace_back(
                    ::uwvm2::uwvm::imported::wasi::wasip1::local_imported::wasix_socket_local_imported_module);
            else
#  endif
                ::uwvm2::uwvm::wasm::storage::preload_local_imported.emplace_back(
                    ::uwvm2::uwvm::imported::wasi::wasip1::local_imported::wasip1_local_imported_module);
# endif
        }
# endif
#endif

#if 0  /// @todo
        if(::uwvm2::uwvm::wasm::storage::local_preload_wasip2)
        {
            // verbose
            if(::uwvm2::uwvm::io::show_verbose) [[unlikely]]
            {
                ::fast_io::io::perr(::uwvm2::uwvm::io::u8log_output,
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                    u8"uwvm: ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_GREEN),
                                    u8"[info]  ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                    u8"Loading local module \"",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                    u8"WASI-Preview2",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                    u8"\". ",                                
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_GREEN),
                                    u8"[",
                                    ::uwvm2::uwvm::io::get_local_realtime(),
                                    u8"] ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_ORANGE),
                                    u8"(verbose)\n",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL));
            }
            /// @todo
        }

        if(::uwvm2::uwvm::wasm::storage::local_preload_wasix)
        {
            // verbose
            if(::uwvm2::uwvm::io::show_verbose) [[unlikely]]
            {
                ::fast_io::io::perr(::uwvm2::uwvm::io::u8log_output,
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                    u8"uwvm: ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_GREEN),
                                    u8"[info]  ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                    u8"Loading local module \"",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                    u8"WASI-X",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                    u8"\". ",                                
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_GREEN),
                                    u8"[",
                                    ::uwvm2::uwvm::io::get_local_realtime(),
                                    u8"] ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_ORANGE),
                                    u8"(verbose)\n",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL));
            }
            /// @todo
        }
#endif

        return static_cast<int>(::uwvm2::uwvm::run::retval::ok);
    }


}  // namespace uwvm2::uwvm::run

#ifndef UWVM_MODULE
// macro
# ifndef UWVM_DISABLE_LOCAL_IMPORTED_WASIP1
#  include <uwvm2/imported/wasi/wasip1/feature/feature_pop_macro.h>  // wasip1
# endif
# include <uwvm2/uwvm/utils/ansies/uwvm_color_pop_macro.h>
# include <uwvm2/utils/macro/pop_macros.h>
#endif
