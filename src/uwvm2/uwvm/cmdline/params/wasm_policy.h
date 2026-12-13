#pragma once
#ifndef UWVM_MODULE
# include <cstddef>
# include <memory>
# include <uwvm2/utils/macro/push_macros.h>
# include <uwvm2/uwvm/utils/ansies/uwvm_color_push_macro.h>
# include <fast_io.h>
# include <uwvm2/utils/ansies/impl.h>
# include <uwvm2/utils/cmdline/impl.h>
# include <uwvm2/uwvm/io/impl.h>
# include <uwvm2/uwvm/utils/ansies/impl.h>
# include <uwvm2/uwvm/wasm/storage/module_policy.h>
#endif
#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif
UWVM_MODULE_EXPORT namespace uwvm2::uwvm::cmdline::params
{
    namespace details
    {
        enum class policy_action { global, add_global_module, group, single, add_module, memory_backend, memory };

        template<policy_action Action>
        inline constexpr void wasm_policy_pretreatment(
            char8_t const* const*& argv_curr,
            char8_t const* const* argv_end,
            ::uwvm2::utils::container::vector<::uwvm2::utils::cmdline::parameter_parsing_results>& pr) noexcept
        {
            if constexpr(Action == policy_action::global || Action == policy_action::group || Action == policy_action::single)
            {
                constexpr int key_off{Action == policy_action::global ? 1 : 2};
                constexpr int val_off{Action == policy_action::global ? 2 : 3};
                if(argv_end - argv_curr > val_off) [[likely]]
                {
                    bool non_null{true};
                    for(int i{1}; i <= val_off; ++i)
                    {
                        if(argv_curr[i] == nullptr) { non_null = false; break; }
                    }
                    if(non_null)
                    {
                        auto const key_str{::uwvm2::utils::container::u8cstring_view{::fast_io::mnp::os_c_str(argv_curr[key_off])}};
                        auto const val_str{::uwvm2::utils::container::u8cstring_view{::fast_io::mnp::os_c_str(argv_curr[val_off])}};
                        bool valid_target{true};
                        if constexpr(val_off == 3)
                        {
                            auto const target_str{::uwvm2::utils::container::u8cstring_view{::fast_io::mnp::os_c_str(argv_curr[1])}};
                            valid_target = !target_str.empty() && target_str.front_unchecked() != u8'-';
                        }
                        if(valid_target && key_str == u8"runtime.compile-threads" && val_str.size() > 1uz && val_str.front_unchecked() == u8'-')
                        {
                            bool negative_digits{true};
                            for(::std::size_t i{1uz}; i != val_str.size(); ++i)
                            {
                                auto const ch{val_str.index_unchecked(i)};
                                if(ch < u8'0' || ch > u8'9') { negative_digits = false; break; }
                            }
                            if(negative_digits)
                            {
                                using kind = ::uwvm2::utils::cmdline::parameter_parsing_results_type;
                                if constexpr(val_off == 3)
                                {
                                    pr.emplace_back_unchecked(::uwvm2::utils::container::u8cstring_view{::fast_io::mnp::os_c_str(argv_curr[1])},
                                                              nullptr, kind::arg);
                                }
                                pr.emplace_back_unchecked(key_str, nullptr, kind::arg);
                                pr.emplace_back_unchecked(val_str, nullptr, kind::occupied_arg);
                                argv_curr += (val_off + 1);
                                return;
                            }
                        }
                    }
                }
            }
            ++argv_curr;
        }

        template<policy_action Action>
        inline constexpr ::uwvm2::utils::cmdline::parameter_return_type wasm_policy_callback(
            ::uwvm2::utils::cmdline::parameter_parsing_results*,
            ::uwvm2::utils::cmdline::parameter_parsing_results* current,
            ::uwvm2::utils::cmdline::parameter_parsing_results* end) noexcept
        {
            namespace policy = ::uwvm2::uwvm::wasm::storage::module_policy;
            using result = ::uwvm2::utils::cmdline::parameter_return_type;
            using kind = ::uwvm2::utils::cmdline::parameter_parsing_results_type;
            constexpr int count{Action == policy_action::memory ? 4 :
                (Action == policy_action::add_global_module ? 1 :
                (Action == policy_action::global || Action == policy_action::add_module ? 2 : 3))};
            auto error = [&](auto const&... reason) noexcept
            {
                ::fast_io::io::perr(::uwvm2::uwvm::io::u8log_output,
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RST_ALL_AND_SET_WHITE),
                                    u8"uwvm: ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_RED),
                                    u8"[error] ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                    u8"Invalid or duplicate Wasm policy setting for ",
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_CYAN),
                                    current->str,
                                    ::uwvm2::uwvm::utils::ansies::diagnostic_color(UWVM_COLOR_U8_WHITE),
                                    reason...,
                                    u8". ",
                                    ::uwvm2::utils::cmdline::print_usage(*current->para),
                                    u8"\n\n");
                return result::return_m1_imme;
            };
            if(end - current <= count) { return error(u8": missing argument"); }
            auto name = [&](unsigned i) { return policy::name_view{current[i].str}; };
            auto option = [&](unsigned i) { return policy::option_view{current[i].str.data(), current[i].str.size()}; };
            for(int i{1}; i <= count; ++i)
            {
                bool const premarked_negative_threads{
                    (Action == policy_action::global || Action == policy_action::group || Action == policy_action::single) &&
                    i == count &&
                    current[i].type == kind::occupied_arg &&
                    current[count - 1].type == kind::arg &&
                    option(static_cast<unsigned>(count - 1)) == u8"runtime.compile-threads" &&
                    !current[i].str.empty() &&
                    current[i].str.front_unchecked() == u8'-'};
                if((!premarked_negative_threads && current[i].type != kind::arg) || current[i].str.empty())
                {
                    return error(u8": empty or unexpected argument");
                }
            }
            auto report_bind_error = [&](policy::scope_bind_status status, policy::name_view mod) noexcept
            {
                switch(status)
                {
                    case policy::scope_bind_status::conflict_global:
                        return error(u8": module '", mod, u8"' is pinned to global scope");
                    case policy::scope_bind_status::conflict_group:
                        return error(u8": module '", mod, u8"' is already bound to a policy group");
                    case policy::scope_bind_status::conflict_single:
                        return error(u8": module '", mod, u8"' already has single-module overrides");
                    case policy::scope_bind_status::duplicate:
                        return error(u8": duplicate scope binding for module '", mod, u8"'");
                    default:
                        return error();
                }
            };
            auto report_set_error = [&](policy::policy_set_status status, policy::option_view key, policy::option_view val) noexcept
            {
                ::uwvm2::utils::container::u8string_view key_sv{key.data(), key.size()};
                ::uwvm2::utils::container::u8string_view val_sv{val.data(), val.size()};
                switch(status)
                {
                    case policy::policy_set_status::unknown_key:
                        return error(u8": unknown policy key '", key_sv, u8"' (use --help policy)");
                    case policy::policy_set_status::invalid_value:
                        return error(u8": invalid value '", val_sv, u8"' for key '", key_sv, u8"'");
                    case policy::policy_set_status::duplicate_setting:
                        return error(u8": duplicate setting for key '", key_sv, u8"'");
                    default:
                        return error();
                }
            };
            if constexpr(Action == policy_action::add_global_module)
            {
                if(!policy::is_legal_policy_name(name(1)))
                { return error(u8": invalid UTF-8 module name '", name(1), u8"'"); }
                if(auto const st{policy::bind_global_module_detailed(name(1))}; st != policy::scope_bind_status::ok)
                { return report_bind_error(st, name(1)); }
            }
            else if constexpr(Action == policy_action::add_module)
            {
                if(!policy::is_legal_policy_name(name(1)) || !policy::is_legal_policy_name(name(2)))
                { return error(u8": group and module names must be valid UTF-8"); }
                if(auto const st{policy::bind_group_module_detailed(name(1), name(2))}; st != policy::scope_bind_status::ok)
                { return report_bind_error(st, name(2)); }
            }
            else if constexpr(Action == policy_action::memory_backend)
            {
                if(!policy::is_legal_policy_name(name(1)))
                { return error(u8": invalid UTF-8 module name '", name(1), u8"'"); }
                auto const index{policy::parse_count(option(2))};
                auto const requested{policy::parse_backend(option(3))};
                if(!index) { return error(u8": invalid memory definition index '", name(2), u8"'"); }
                if(!requested) { return error(u8": invalid tag backend '", name(3), u8"'"); }
                auto& overrides{policy::owner_backends.try_emplace(policy::owned_name{name(1)}).first->second};
                if(!overrides.try_emplace(*index, *requested).second)
                { return error(u8": duplicate tag backend for module '", name(1), u8"' local memory [", *index, u8"]"); }
            }
            else if constexpr(Action == policy_action::memory)
            {
                if(!policy::is_legal_policy_name(name(1)))
                { return error(u8": invalid UTF-8 module name '", name(1), u8"'"); }
                auto const index{policy::parse_count(option(2))};
                if(!index) { return error(u8": invalid memory index '", name(2), u8"'"); }
                auto const key{option(3)};
                auto const val{option(4)};
                if(key == u8"runtime.memtag")
                {
                    ::std::optional<policy::memtag_mode> mode{};
                    if(!policy::set_memtag_mode(mode, val)) { return report_set_error(policy::policy_set_status::invalid_value, key, val); }
                    auto& overrides{policy::memory_modes.try_emplace(policy::owned_name{name(1)}).first->second};
                    if(!overrides.try_emplace(*index, *mode).second)
                    { return error(u8": duplicate runtime.memtag for module '", name(1), u8"' memory [", *index, u8"]"); }
                }
                else if(key == u8"runtime.memtag-backend")
                {
                    auto const requested{policy::parse_backend(val)};
                    if(!requested) { return report_set_error(policy::policy_set_status::invalid_value, key, val); }
                    auto& overrides{policy::memory_backends.try_emplace(policy::owned_name{name(1)}).first->second};
                    if(!overrides.try_emplace(*index, *requested).second)
                    { return error(u8": duplicate runtime.memtag-backend for module '", name(1), u8"' memory [", *index, u8"]"); }
                }
                else if(key == u8"runtime.memory-pages")
                {
                    auto const pages{policy::parse_memory_pages(val)};
                    if(!pages) { return report_set_error(policy::policy_set_status::invalid_value, key, val); }
                    auto& overrides{policy::memory_page_limits.try_emplace(policy::owned_name{name(1)}).first->second};
                    if(!overrides.try_emplace(*index, *pages).second)
                    { return error(u8": duplicate runtime.memory-pages for module '", name(1), u8"' memory [", *index, u8"]"); }
                }
                else if(key == u8"runtime.memory-reservation-bytes")
                {
                    auto const bytes{policy::parse_memory_reservation_bytes(val)};
                    if(!bytes) { return report_set_error(policy::policy_set_status::invalid_value, key, val); }
                    auto& overrides{policy::memory_reservations.try_emplace(policy::owned_name{name(1)}).first->second};
                    if(!overrides.try_emplace(*index, *bytes).second)
                    { return error(u8": duplicate runtime.memory-reservation-bytes for module '", name(1), u8"' memory [", *index, u8"]"); }
                }
                else
                {
                    return report_set_error(policy::policy_set_status::unknown_key, key, val);
                }
            }
            else if constexpr(Action == policy_action::global)
            {
                if(auto const st{policy::set_detailed(policy::global, option(1), option(2))}; st != policy::policy_set_status::ok)
                { return report_set_error(st, option(1), option(2)); }
            }
            else if constexpr(Action == policy_action::group)
            {
                if(!policy::is_legal_policy_name(name(1)))
                { return error(u8": invalid UTF-8 group name '", name(1), u8"'"); }
                auto const target{policy::groups.try_emplace(policy::owned_name{name(1)}).first};
                if(auto const st{policy::set_detailed(target->second.settings, option(2), option(3))}; st != policy::policy_set_status::ok)
                { return report_set_error(st, option(2), option(3)); }
                target->second.has_settings = true;
            }
            else
            {
                if(!policy::is_legal_policy_name(name(1)))
                { return error(u8": invalid UTF-8 module name '", name(1), u8"'"); }
                policy::layer* single{};
                if(auto const bst{policy::open_single_module_detailed(name(1), single)}; bst != policy::scope_bind_status::ok || single == nullptr)
                { return report_bind_error(bst, name(1)); }
                if(auto const st{policy::set_detailed(*single, option(2), option(3))}; st != policy::policy_set_status::ok)
                { return report_set_error(st, option(2), option(3)); }
            }
            for(int i{1}; i <= count; ++i) { current[i].type = kind::occupied_arg; }
            return result::def;
        }
    }

#if defined(__clang__)
# pragma clang diagnostic push
# pragma clang diagnostic ignored "-Wbraced-scalar-init"
#endif
    inline constexpr ::uwvm2::utils::cmdline::parameter wasm_policy_global{
        .name{u8"--wasm-policy-global"},
        .describe{u8"Set a default Wasm module policy (parser.*, init.*, runtime.*). Use --help policy for all keys."},
        .usage{u8"<key> <value>"},
        .handle = &details::wasm_policy_callback<details::policy_action::global>,
        .pretreatment = &details::wasm_policy_pretreatment<details::policy_action::global>,
        .cate = ::uwvm2::utils::cmdline::categorization::wasm};
    inline constexpr ::uwvm2::utils::cmdline::parameter wasm_policy_global_add_module{
        .name{u8"--wasm-policy-global-add-module"},
        .describe{u8"Explicitly pin one Wasm module to pure global policy scope; conflicts with group and single bindings."},
        .usage{u8"<module>"}, .handle = &details::wasm_policy_callback<details::policy_action::add_global_module>,
        .cate = ::uwvm2::utils::cmdline::categorization::wasm};
    inline constexpr ::uwvm2::utils::cmdline::parameter wasm_policy_group{
        .name{u8"--wasm-policy-group"}, .describe{u8"Override a Wasm policy setting for members of a named group."},
        .usage{u8"<group> <key> <value>"},
        .handle = &details::wasm_policy_callback<details::policy_action::group>,
        .pretreatment = &details::wasm_policy_pretreatment<details::policy_action::group>,
        .cate = ::uwvm2::utils::cmdline::categorization::wasm};
    inline constexpr ::uwvm2::utils::cmdline::parameter wasm_policy_group_add_module{
        .name{u8"--wasm-policy-group-add-module"}, .describe{u8"Bind a Wasm module name to one policy group. Membership is independent of WASI."},
        .usage{u8"<group> <module>"}, .handle = &details::wasm_policy_callback<details::policy_action::add_module>,
        .cate = ::uwvm2::utils::cmdline::categorization::wasm};
    inline constexpr ::uwvm2::utils::cmdline::parameter wasm_policy_single{
        .name{u8"--wasm-policy-single"}, .describe{u8"Override one Wasm policy setting for a named module after its group settings."},
        .usage{u8"<module> <key> <value>"},
        .handle = &details::wasm_policy_callback<details::policy_action::single>,
        .pretreatment = &details::wasm_policy_pretreatment<details::policy_action::single>,
        .cate = ::uwvm2::utils::cmdline::categorization::wasm};
    inline constexpr ::uwvm2::utils::cmdline::parameter wasm_policy_memory_backend{
        .name{u8"--wasm-policy-memory-backend"}, .describe{u8"Override the tag backend for one local memory definition. The default auto policy prefers a usable checked hardware mapping."},
        .usage{u8"<module> <local-definition-index> <software|auto|arm-mte|x86-mtt>"},
        .handle = &details::wasm_policy_callback<details::policy_action::memory_backend>,
        .cate = ::uwvm2::utils::cmdline::categorization::wasm};
    inline constexpr ::uwvm2::utils::cmdline::parameter wasm_policy_memory{
        .name{u8"--wasm-policy-memory"}, .describe{u8"Override a per-memory policy (runtime.memtag, runtime.memtag-backend, runtime.memory-pages, runtime.memory-reservation-bytes) by Wasm memory index."},
        .usage{u8"<module> <memory-index> <key> <value>"},
        .handle = &details::wasm_policy_callback<details::policy_action::memory>,
        .cate = ::uwvm2::utils::cmdline::categorization::wasm};
#if defined(__clang__)
# pragma clang diagnostic pop
#endif

    [[nodiscard]] inline constexpr bool is_wasm_module_policy_parameter(::uwvm2::utils::cmdline::parameter const* parameter) noexcept
    {
        return parameter == &wasm_policy_global || parameter == &wasm_policy_global_add_module ||
            parameter == &wasm_policy_group || parameter == &wasm_policy_group_add_module ||
            parameter == &wasm_policy_single || parameter == &wasm_policy_memory_backend || parameter == &wasm_policy_memory;
    }
}

#ifndef UWVM_MODULE
# include <uwvm2/uwvm/utils/ansies/uwvm_color_pop_macro.h>
# include <uwvm2/utils/macro/pop_macros.h>
#endif
