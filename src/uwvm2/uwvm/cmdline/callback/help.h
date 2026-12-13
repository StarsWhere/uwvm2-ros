/*************************************************************
 * UlteSoft WebAssembly Virtual Machine (Version 2)          *
 * Copyright (c) 2025-present UlteSoft. All rights reserved. *
 * Licensed under the APL-2.0 License (see LICENSE file).    *
 *************************************************************/

/**
 * @author      MacroModel
 * @version     2.0.0
 * @date        2025-04-07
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
# include <memory>
# include <utility>
// macro
# include <uwvm2/utils/macro/push_macros.h>
# include <uwvm2/uwvm/utils/ansies/uwvm_color_push_macro.h>
# include <uwvm2/imported/wasi/feature/feature_push_macro.h>  // wasi
// import
# include <fast_io.h>
# include <uwvm2/utils/container/impl.h>
# include <uwvm2/utils/ansies/impl.h>
# include <uwvm2/utils/cmdline/impl.h>
# include <uwvm2/uwvm/io/impl.h>
# include <uwvm2/uwvm/utils/ansies/impl.h>
# include <uwvm2/uwvm/cmdline/impl.h>
# include <uwvm2/uwvm/cmdline/params/impl.h>
#endif

#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif

UWVM_MODULE_EXPORT namespace uwvm2::uwvm::cmdline::params::details
{
    template <::std::size_t N>
    inline constexpr ::uwvm2::utils::container::array<char8_t, N + 1> u8nspace() noexcept
    {
        ::uwvm2::utils::container::array<char8_t, N + 1> res{};

        for(::std::size_t i{}; i != N; ++i) { res[i] = u8' '; }

        res[N] = u8'\0';

        return res;
    }

    // max parameter + left "  " + right "  "
    inline constexpr auto parameter_max_principal_name_size_u8nspace{u8nspace<::uwvm2::uwvm::cmdline::parameter_max_principal_name_size + 4>()};

    template <typename Stm>
    inline constexpr void help_output_singal_cate(Stm && stm, ::uwvm2::utils::cmdline::categorization cate) noexcept
    {
        for(auto const p: ::uwvm2::uwvm::cmdline::parameters)
        {
            if(p->cate != cate) { continue; }
            ::fast_io::io::perr(::std::forward<Stm>(stm),
                                u8"  ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_GREEN),
                                ::fast_io::mnp::left(p->name, ::uwvm2::uwvm::cmdline::parameter_max_principal_name_size));
            ::fast_io::io::perrln(::std::forward<Stm>(stm),
                                  ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                  u8"  -----  ",
                                  ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                  p->describe);
            ::fast_io::io::perrln(::std::forward<Stm>(stm),
                                  parameter_max_principal_name_size_u8nspace.element,
                                  ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_PURPLE),
                                  u8"Usage: ",
                                  ::uwvm2::utils::cmdline::print_usage(*p)
                                  // print_usage comes with UWVM_COLOR_U8_RST_ALL
            );
        }
    }

    template <typename Stm>
    inline constexpr void help_output_all(Stm && stm) noexcept
    {
        for(auto const p: ::uwvm2::uwvm::cmdline::parameters)
        {
            ::fast_io::io::perr(::std::forward<Stm>(stm),
                                u8"  ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_GREEN),
                                ::fast_io::mnp::left(p->name, ::uwvm2::uwvm::cmdline::parameter_max_principal_name_size));
            ::fast_io::io::perrln(::std::forward<Stm>(stm),
                                  ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                  u8"  -----  ",
                                  ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                  p->describe);
            ::fast_io::io::perrln(::std::forward<Stm>(stm),
                                  parameter_max_principal_name_size_u8nspace.element,
                                  ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_PURPLE),
                                  u8"Usage: ",
                                  ::uwvm2::utils::cmdline::print_usage(*p)
                                  // print_usage comes with UWVM_COLOR_U8_RST_ALL
            );
        }
    }

#if defined(UWVM_MODULE)
    extern "C++" UWVM_GNU_COLD
#else
    UWVM_GNU_COLD inline constexpr
#endif
        ::uwvm2::utils::cmdline::parameter_return_type help_callback([[maybe_unused]] ::uwvm2::utils::cmdline::parameter_parsing_results * para_begin,
                                                                     ::uwvm2::utils::cmdline::parameter_parsing_results * para_curr,
                                                                     ::uwvm2::utils::cmdline::parameter_parsing_results * para_end) noexcept
    {
        // No copies will be made here.
        auto u8log_output_osr{::fast_io::operations::output_stream_ref(::uwvm2::uwvm::io::u8log_output)};
        // Add raii locks while unlocking operations
        ::fast_io::operations::decay::stream_ref_decay_lock_guard u8log_output_lg{
            ::fast_io::operations::decay::output_stream_mutex_ref_decay(u8log_output_osr)};
        // No copies will be made here.
        auto u8log_output_ul{::fast_io::operations::decay::output_stream_unlocked_ref_decay(u8log_output_osr)};

        // [... curr] ...
        // [  safe  ] unsafe (could be the module_end)
        //      ^^ para_curr

        auto currp1{para_curr + 1u};

        // [... curr] ...
        // [  safe  ] unsafe (could be the module_end)
        //            ^^ currp1

        // Check for out-of-bounds and not-argument
        if(currp1 == para_end || currp1->type != ::uwvm2::utils::cmdline::parameter_parsing_results_type::arg) [[unlikely]]
        {
            // (currp1 == para_end):
            // [... curr] (end) ...
            // [  safe  ] unsafe (could be the module_end)
            //            ^^ currp1

            // (currp1->type != ::uwvm2::utils::cmdline::parameter_parsing_results_type::arg):
            // [... curr para] ...
            // [     safe    ] unsafe (could be the module_end)
            //           ^^ currp1

            ::fast_io::io::perr(u8log_output_ul,
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                u8"Arguments:\n");
            help_output_singal_cate(u8log_output_ul, ::uwvm2::utils::cmdline::categorization::global);
            // help_output_singal_cate comes with UWVM_COLOR_U8_RST_ALL

            // display other parameter
#if defined(UWVM2_USE_HUGE_FAST_IO_CPO_OUTPUT)
            ::fast_io::io::perr(u8log_output_ul,
                                // ln
                                u8"\n",
                                u8"  <update>  -----  Use \"--help update\" to display production update arguments.\n\n",
                                // debug
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_CYAN),
                                u8"  ",
                                ::fast_io::mnp::left(u8"<debug>", ::uwvm2::uwvm::cmdline::parameter_max_principal_name_size),
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                u8"  -----  ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"Use \"",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                u8"--help debug",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"\" to display the debug arguments." u8"\n\n",
                                // wasm
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_CYAN),
                                u8"  ",
                                ::fast_io::mnp::left(u8"<wasm>", ::uwvm2::uwvm::cmdline::parameter_max_principal_name_size),
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                u8"  -----  ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"Use \"",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                u8"--help wasm",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"\" to display the wasm arguments." u8"\n\n",
                                // secure
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_CYAN),
                                u8"  ",
                                ::fast_io::mnp::left(u8"<secure>", ::uwvm2::uwvm::cmdline::parameter_max_principal_name_size),
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                u8"  -----  ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"Use \"",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                u8"--help secure",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"\" to display the secure arguments.\n\n",
                                // runtime
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_CYAN),
                                u8"  ",
                                ::fast_io::mnp::left(u8"<runtime>", ::uwvm2::uwvm::cmdline::parameter_max_principal_name_size),
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                u8"  -----  ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"Use \"",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                u8"--help runtime",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"\" to display the runtime arguments." u8"\n\n",
                                // log
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_CYAN),
                                u8"  ",
                                ::fast_io::mnp::left(u8"<log>", ::uwvm2::uwvm::cmdline::parameter_max_principal_name_size),
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                u8"  -----  ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"Use \"",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                u8"--help log",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"\" to display the log arguments." u8"\n\n",
#if defined(UWVM_IMPORT_WASI)
                                // wasi
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_CYAN),
                                u8"  ",
                                ::fast_io::mnp::left(u8"<wasi>", ::uwvm2::uwvm::cmdline::parameter_max_principal_name_size),
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                u8"  -----  ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"Use \"",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                u8"--help wasi",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"\" to display the wasi arguments." u8"\n\n",
#endif
                                // endl
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL));
#else
            // Keep the ordinary build's fast_io CPO arity bounded.  One giant perr call makes Clang instantiate a
            // single type graph containing every help row and can require tens of GiB on cross targets.  The huge-CPO
            // opt-in above preserves the original one-call form; this path emits byte-identical rows through one
            // reusable, fixed-signature instantiation.
            ::fast_io::io::perr(u8log_output_ul, u8"\n");
            auto const output_category_hint{[&](::fast_io::u8string_view display_name, ::fast_io::u8string_view argument_name) constexpr noexcept {
                ::fast_io::io::perr(u8log_output_ul,
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_CYAN),
                                    u8"  ",
                                    ::fast_io::mnp::left(display_name, ::uwvm2::uwvm::cmdline::parameter_max_principal_name_size));
                ::fast_io::io::perr(u8log_output_ul,
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                    u8"  -----  ");
                ::fast_io::io::perr(u8log_output_ul,
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                    u8"Use \"");
                ::fast_io::io::perr(u8log_output_ul,
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_YELLOW),
                                    u8"--help ",
                                    argument_name);
                ::fast_io::io::perr(u8log_output_ul,
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                    u8"\" to display the ");
                ::fast_io::io::perr(u8log_output_ul, argument_name, u8" arguments.\n\n");
            }};
            output_category_hint(u8"<debug>", u8"debug");
            output_category_hint(u8"<update>", u8"update");
            output_category_hint(u8"<wasm>", u8"wasm");
            output_category_hint(u8"<policy>", u8"policy");
            output_category_hint(u8"<secure>", u8"secure");
            output_category_hint(u8"<runtime>", u8"runtime");
            output_category_hint(u8"<wasithread>", u8"wasithread");
            output_category_hint(u8"<log>", u8"log");
#if defined(UWVM_IMPORT_ROS1)
            output_category_hint(u8"<ros1 deprecated>", u8"ros1");
#endif
#if defined(UWVM_IMPORT_ROS2)
            output_category_hint(u8"<ros2 deprecated>", u8"ros2");
#endif
#if defined(UWVM_IMPORT_ROSV2)
            output_category_hint(u8"<rosv2>", u8"rosv2");
#endif
#if defined(UWVM_IMPORT_WASI)
            output_category_hint(u8"<wasi>", u8"wasi");
#endif
            ::fast_io::io::perr(u8log_output_ul,
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL));
#endif

            // Here, guard will perform destructors.
            return ::uwvm2::utils::cmdline::parameter_return_type::return_imme;
        }

        // [... curr arg1] ...
        // [     safe     ] unsafe (could be the module_end)
        //           ^^ currp1

        currp1->type = ::uwvm2::utils::cmdline::parameter_parsing_results_type::occupied_arg;

        if(auto const currp1_str{currp1->str}; currp1_str == u8"all")
        {
            ::fast_io::io::perr(u8log_output_ul,
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                u8"Arguments:\n");
            help_output_all(u8log_output_ul);
            // help_output_all comes with UWVM_COLOR_U8_RST_ALL
            ::fast_io::io::perrln(u8log_output_ul);
        }
        else if(currp1_str == u8"global")
        {
            ::fast_io::io::perr(u8log_output_ul,
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                u8"Arguments:\n",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_CYAN),
                                u8"  <global>",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8":\n");
            help_output_singal_cate(u8log_output_ul, ::uwvm2::utils::cmdline::categorization::global);
            // help_output_singal_cate comes with UWVM_COLOR_U8_RST_ALL
            ::fast_io::io::perrln(u8log_output_ul);
        }
#if defined(UWVM_IMPORT_ROS1)
        else if(currp1_str == u8"ros1")
        {
            help_output_singal_cate(u8log_output_ul, ::uwvm2::utils::cmdline::categorization::ros1);
        }
#endif
#if defined(UWVM_IMPORT_ROSV2)
        else if(currp1_str == u8"rosv2")
        {
            help_output_singal_cate(u8log_output_ul, ::uwvm2::utils::cmdline::categorization::ros_scene);
        }
#endif
#if defined(UWVM_IMPORT_ROS2)
        else if(currp1_str == u8"ros2")
        {
            help_output_singal_cate(u8log_output_ul, ::uwvm2::utils::cmdline::categorization::ros2);
        }
#endif
        else if(currp1_str == u8"wasithread" || currp1_str == u8"I1T")
        {
            help_output_singal_cate(u8log_output_ul, ::uwvm2::utils::cmdline::categorization::wasithread);
        }
        else if(currp1_str == u8"update")
        {
            ::fast_io::io::perrln(u8log_output_ul, u8"Production update arguments (signed, exclusive transfer):");
            help_output_singal_cate(u8log_output_ul, ::uwvm2::utils::cmdline::categorization::update);
            ::fast_io::io::perrln(u8log_output_ul, u8"  prepare -> ready/fence -> durable external COMMIT -> activate; no rollback.\n"
                u8"  Requires LLVM full, immutable source, fixed contract, authenticated local launcher.\n"
                u8"  See documents/runtime/production-update.md for exact supported scope and wire format.");
        }
        else if(currp1_str == u8"debug")
        {
            ::fast_io::io::perr(u8log_output_ul,
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                u8"Arguments:\n",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_CYAN),
                                u8"  <debug>",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8":\n");
            help_output_singal_cate(u8log_output_ul, ::uwvm2::utils::cmdline::categorization::debug);
            // help_output_singal_cate comes with UWVM_COLOR_U8_RST_ALL
            ::fast_io::io::perrln(u8log_output_ul);
        }
        else if(currp1_str == u8"secure")
        {
            ::fast_io::io::perrln(u8log_output_ul, u8"Secure execution arguments:");
            help_output_singal_cate(u8log_output_ul, ::uwvm2::utils::cmdline::categorization::secure);
            ::fast_io::io::perrln(u8log_output_ul,
                u8"  --secure module <wasm-path> <protected-policy-path> (repeatable)\n"
                u8"  --secure named-module <wasm-path> <protected-policy-path> <expected-id> (shared policies)\n"
                u8"  --secure help\n  --secure status\n"
                u8"Only explicitly selected modules require signatures; other modules retain ordinary behavior.");
        }
        else if(currp1_str == u8"wasm")
        {
            ::fast_io::io::perr(u8log_output_ul,
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                u8"Arguments:\n",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_CYAN),
                                u8"  <wasm>",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8":\n");
            help_output_singal_cate(u8log_output_ul, ::uwvm2::utils::cmdline::categorization::wasm);
            // help_output_singal_cate comes with UWVM_COLOR_U8_RST_ALL
            ::fast_io::io::perrln(u8log_output_ul);
        }
        else if(currp1_str == u8"policy")
        {
            ::fast_io::io::perr(
                u8log_output_ul,
                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                u8"Module Policy Scopes & Precedence:\n",
                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL),
                u8"  built-in defaults -> --wasm-policy-global -> --wasm-policy-group (+ --wasm-policy-group-add-module) -> --wasm-policy-single -> --wasm-policy-memory / --wasm-policy-memory-backend\n"
                u8"  --wasm-policy-global-add-module <module> pins a module exclusively to global scope (conflicts with group and single).\n\n"
                u8"Parser Keys (parser.*):\n"
                u8"  parser.baseline                        mvp | wasm1p1 | wasm2 | wasm3\n"
                u8"  parser.<feature>                       on | off  (multi-value, reference-types, table-instructions, multiple-tables,\n"
                u8"                                                   bulk-memory, sign-extension, nontrapping-float-to-int, simd,\n"
                u8"                                                   extended-const, table-initializer, relaxed-simd, multi-memory,\n"
                u8"                                                   threads, tail-call, memory64, custom-page-sizes, table64,\n"
                u8"                                                   function-references, gc, exceptions, adm, memtag)\n"
                u8"  parser.limit.<quota>                   non-negative size_t ('-' and '_' interchangeable):\n"
                u8"                                         input-bytes, type-metadata-bytes, function-body-bytes, module-code-bytes,\n"
                u8"                                         section_storage_bytes, custom_sections, codesec_codes, code_locals,\n"
                u8"                                         const_expr_opcodes, datacountsec_count, datasec_entries, tagsec_count,\n"
                u8"                                         elemsec_expr, elemsec_funcidx, elemsec_elems, exportsec_exports,\n"
                u8"                                         globalsec_globals, importsec_imports, memorysec_memories, tablesec_tables,\n"
                u8"                                         typesec_types, custom_name_funcnames, custom_name_codelocal_funcs,\n"
                u8"                                         custom_name_codelocal_name_per_funcs, custom_name_local_names, custom_name_diagnostics\n\n"
                u8"Initializer Keys (init.*):\n"
                u8"  init.imported-<field>                  functions | tables | memories | globals | tags  (<count:size_t>)\n"
                u8"  init.local-defined-<field>             functions | codes | tables | memories | globals | tags | elements | datas (<count:size_t>)\n"
                u8"  init.element-expressions               <count:size_t>\n"
                u8"  init.allocation-bytes                  <bytes:size_t> (per local memory/table, <= ptrdiff_t max)\n\n"
                u8"Runtime Module Keys (runtime.*):\n"
                u8"  runtime.llvm.policy                    default | debug | fast-compile | balanced | max\n"
                u8"  runtime.llvm.full-policy               auto | debug | legacy-light | pb-o1 | pb-o2 | pb-o3\n"
                u8"  runtime.llvm.cache                     on | off\n"
                u8"  runtime.compile-threads                default | aggressive | max-<K> | <count:ssize_t>\n"
                u8"  runtime.scheduling-policy              func_count:<N> | code_size:<bytes> ('-' and '_' interchangeable, > 0)\n"
                u8"  runtime.interpreter.loop-unwind        on | off\n"
                u8"  runtime.interpreter.loop-unwind-max-size <bytes:size_t>\n"
                u8"  runtime.interpreter.opcode-combine     disable | soft | heavy | extra\n"
                u8"  runtime.interpreter.delay-local        on | off\n"
                u8"  runtime.interpreter.instruction-reorder on | off\n"
                u8"  runtime.memory-pages                   <min>[:<max>] (size_t Wasm pages, max >= min)\n"
                u8"  runtime.memory-reservation-bytes       <bytes:u64> (> 0, <= host mmap hard limit)\n"
                u8"  runtime.memtag                         checked | unchecked | no\n"
                u8"  runtime.memtag-backend                 auto | software | arm-mte | x86-mtt\n\n"
                u8"Per-Memory Keys (--wasm-policy-memory <module> <memory-index> <key> <value>):\n"
                u8"  (<memory-index> covers Wasm index space: imports 0..M_imp-1, then local definitions M_imp..)\n"
                u8"  runtime.memtag                         checked | unchecked | no (any WasmMTE memory; resolved owner must agree on 'no')\n"
                u8"  runtime.memtag-backend                 auto | software | arm-mte | x86-mtt (locally defined WasmMTE memory)\n"
                u8"  runtime.memory-pages                   <min>[:<max>] (locally defined memory)\n"
                u8"  runtime.memory-reservation-bytes       <bytes:u64> (locally defined memory)\n\n");
        }
        else if(currp1_str == u8"runtime")
        {
            ::fast_io::io::perr(u8log_output_ul,
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                u8"Arguments:\n",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_CYAN),
                                u8"  <runtime>",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8":\n");
            help_output_singal_cate(u8log_output_ul, ::uwvm2::utils::cmdline::categorization::runtime);
            // help_output_singal_cate comes with UWVM_COLOR_U8_RST_ALL
            ::fast_io::io::perrln(u8log_output_ul);
        }
        else if(currp1_str == u8"log")
        {
            ::fast_io::io::perr(u8log_output_ul,
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                u8"Arguments:\n",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_CYAN),
                                u8"  <log>",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8":\n");
            help_output_singal_cate(u8log_output_ul, ::uwvm2::utils::cmdline::categorization::log);
            // help_output_singal_cate comes with UWVM_COLOR_U8_RST_ALL
            ::fast_io::io::perrln(u8log_output_ul);
        }
#if defined(UWVM_IMPORT_WASI)
        else if(currp1_str == u8"wasi")
        {
            ::fast_io::io::perr(u8log_output_ul,
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                u8"Arguments:\n",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_LT_CYAN),
                                u8"  <wasi>",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8":\n");
            help_output_singal_cate(u8log_output_ul, ::uwvm2::utils::cmdline::categorization::wasi);
            // help_output_singal_cate comes with UWVM_COLOR_U8_RST_ALL
            ::fast_io::io::perrln(u8log_output_ul);
        }
#endif
        else
        {
            ::fast_io::io::perr(u8log_output_ul,
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                u8"uwvm: ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RED),
                                u8"[error] ",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"Invalid Extra Help Name \"",
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_CYAN),
                                currp1_str,
                                ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                u8"\". Usage: ",
                                ::uwvm2::utils::cmdline::print_usage(::uwvm2::uwvm::cmdline::params::help),
                                // print_usage comes with UWVM_COLOR_U8_RST_ALL
                                u8"\n\n");

            // Here, guard will perform destructors.
            return ::uwvm2::utils::cmdline::parameter_return_type::return_m1_imme;
        }

        // Here, guard will perform destructors.
        return ::uwvm2::utils::cmdline::parameter_return_type::return_imme;
    }

}  // namespace uwvm2::uwvm::cmdline::params::details

#ifndef UWVM_MODULE
# include <uwvm2/imported/wasi/feature/feature_pop_macro.h>  // wasi
# include <uwvm2/uwvm/utils/ansies/uwvm_color_pop_macro.h>
# include <uwvm2/utils/macro/pop_macros.h>
#endif
