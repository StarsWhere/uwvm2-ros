// Cold, host-supplied Wasm module policies. These keys are independent of
// host-import permissions and of process-wide address-space reservations.
#pragma once
#include <uwvm2/utils/allocator/resource_limit.h>
#ifndef UWVM_MODULE
# include <algorithm>
# include <array>
# include <cstddef>
# include <cstdint>
# include <limits>
# include <uwvm2/object/memory/linear/mmap_reservation.h>
# include <uwvm2/uwvm/runtime/macro/push_macros.h>
# include <initializer_list>
# include <utility>
# include <optional>
# include <string_view>
# include <uwvm2/utils/container/impl.h>
# include <uwvm2/utils/utf/impl.h>
# include <uwvm2/extension/memtag/execution_policy.h>
# include <uwvm2/uwvm/runtime/initializer/init_limit.h>
# include <uwvm2/uwvm/wasm/type/para.h>
#endif
#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif
UWVM_MODULE_EXPORT namespace uwvm2::uwvm::wasm::storage::module_policy
{
    using name_view = ::uwvm2::utils::container::u8string_view;
    using owned_name = ::uwvm2::utils::container::u8string;
    using option_view = ::std::u8string_view;
    using parser_policy = ::uwvm2::parser::wasm::standard::wasm1p1::features::wasm_binfmt1p1_feature_parameter;
    namespace runtime_mode = ::uwvm2::uwvm::runtime::runtime_mode;
    namespace features = ::uwvm2::uwvm::wasm::feature;
    namespace wasm1p1 = ::uwvm2::parser::wasm::standard::wasm1p1::features;
    using parameters = ::uwvm2::uwvm::wasm::type::wasm_parameter_t;
    using baseline = wasm1p1::wasm_feature_cli_mode;
    using init_limits = ::uwvm2::uwvm::wasm::type::module_initializer_limits;
    using backend = ::uwvm2::extension::memtag::owner_backend;
    using memtag_mode = ::uwvm2::extension::memtag::runtime_tag_mode;
    template<typename T>
    using named_map = ::uwvm2::utils::container::unordered_flat_map<owned_name, T,
        ::uwvm2::utils::container::pred::u8string_view_hash, ::uwvm2::utils::container::pred::u8string_view_equal>;

    struct feature_setting
    {
        option_view name;
        bool parser_policy::* disabled;
        bool parser_policy::* explicit_on{};
        bool parser_policy::* explicit_off{};
    };

    inline constexpr feature_setting feature_settings[]{
#define UWVM_MODULE_POLICY_FEATURE(name, member) {u8"parser." name, &parser_policy::disable_##member, &parser_policy::explicit_enable_##member, &parser_policy::explicit_disable_##member}
        UWVM_MODULE_POLICY_FEATURE("multi-value", multi_value),
        UWVM_MODULE_POLICY_FEATURE("reference-types", reference_types),
        UWVM_MODULE_POLICY_FEATURE("table-instructions", table_instructions),
        UWVM_MODULE_POLICY_FEATURE("multiple-tables", multiple_tables),
        UWVM_MODULE_POLICY_FEATURE("bulk-memory", bulk_memory),
        UWVM_MODULE_POLICY_FEATURE("sign-extension", sign_extension),
        UWVM_MODULE_POLICY_FEATURE("nontrapping-float-to-int", nontrapping_float_to_int),
        UWVM_MODULE_POLICY_FEATURE("simd", simd),
        UWVM_MODULE_POLICY_FEATURE("extended-const", extended_const),
        UWVM_MODULE_POLICY_FEATURE("table-initializer", table_initializer),
        UWVM_MODULE_POLICY_FEATURE("relaxed-simd", relaxed_simd),
        UWVM_MODULE_POLICY_FEATURE("multi-memory", multi_memory),
        UWVM_MODULE_POLICY_FEATURE("threads", threads),
        UWVM_MODULE_POLICY_FEATURE("tail-call", tail_call),
        UWVM_MODULE_POLICY_FEATURE("memory64", memory64),
        UWVM_MODULE_POLICY_FEATURE("custom-page-sizes", custom_page_sizes),
        UWVM_MODULE_POLICY_FEATURE("table64", table64),
        UWVM_MODULE_POLICY_FEATURE("function-references", function_references),
        UWVM_MODULE_POLICY_FEATURE("gc", gc),
        UWVM_MODULE_POLICY_FEATURE("exceptions", exceptions),
#undef UWVM_MODULE_POLICY_FEATURE
        {u8"parser.adm", &parser_policy::disable_adm_extension},
        {u8"parser.memtag", &parser_policy::disable_memtag_extension}
    };

    struct parser_count_setting
    {
        option_view name;
        ::std::size_t& (*get)(parameters&) noexcept;
        bool inherits_process_limit{};
    };

    inline constexpr parser_count_setting parser_counts[]{
#define UWVM_PARSER_COUNT(name, limits, member, ...) {u8"" name, [](parameters& p) noexcept -> ::std::size_t& { return (limits).member; } __VA_OPT__(,) __VA_ARGS__}
        UWVM_PARSER_COUNT("codesec_codes", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_code_sec_codes),
        UWVM_PARSER_COUNT("const_expr_opcodes", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_const_expr_opcodes),
        UWVM_PARSER_COUNT("section_storage_bytes", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_section_storage_bytes),
        UWVM_PARSER_COUNT("type-metadata-bytes", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_type_metadata_bytes, true),
        UWVM_PARSER_COUNT("function-body-bytes", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_function_body_bytes, true),
        UWVM_PARSER_COUNT("module-code-bytes", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_module_code_bytes, true),
        UWVM_PARSER_COUNT("custom_sections", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_custom_sections),
        UWVM_PARSER_COUNT("code_locals", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_code_locals),
        UWVM_PARSER_COUNT("datacountsec_count", features::wasm_binfmt_ver1_wasm1p1_parameter(p.binfmt1_para).parser_limit, max_data_count_sec_count),
        UWVM_PARSER_COUNT("datasec_entries", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_data_sec_entries),
        UWVM_PARSER_COUNT("tagsec_count", features::wasm_binfmt_ver1_wasm1p1_parameter(p.binfmt1_para).parser_limit, max_tag_sec_entries),
        UWVM_PARSER_COUNT("elemsec_expr", features::wasm_binfmt_ver1_wasm1p1_parameter(p.binfmt1_para).parser_limit, max_elem_sec_expr),
        UWVM_PARSER_COUNT("elemsec_funcidx", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_elem_sec_funcidx),
        UWVM_PARSER_COUNT("elemsec_elems", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_elem_sec_elems),
        UWVM_PARSER_COUNT("exportsec_exports", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_export_sec_exports),
        UWVM_PARSER_COUNT("globalsec_globals", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_global_sec_globals),
        UWVM_PARSER_COUNT("importsec_imports", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_import_sec_imports),
        UWVM_PARSER_COUNT("memorysec_memories", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_memory_sec_memories),
        UWVM_PARSER_COUNT("tablesec_tables", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_table_sec_tables),
        UWVM_PARSER_COUNT("typesec_types", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_type_sec_types),
        UWVM_PARSER_COUNT("custom_name_funcnames", p.name_parser.name_parser_limit, max_name_sec_function_names),
        UWVM_PARSER_COUNT("custom_name_codelocal_funcs", p.name_parser.name_parser_limit, max_name_sec_code_local_functions),
        UWVM_PARSER_COUNT("custom_name_codelocal_name_per_funcs", p.name_parser.name_parser_limit, max_name_sec_code_local_names_per_function),
        UWVM_PARSER_COUNT("custom_name_local_names", p.name_parser.name_parser_limit, max_local_names),
        UWVM_PARSER_COUNT("custom_name_diagnostics", p.name_parser.name_parser_limit, max_diagnostics),
        UWVM_PARSER_COUNT("input-bytes", features::wasm_binfmt_ver1_wasm1_parameter(p.binfmt1_para).parser_limit, max_input_bytes, true),
#undef UWVM_PARSER_COUNT
    };

    [[nodiscard]] inline constexpr bool policy_token_equals(option_view a, option_view b) noexcept
    {
        if(a.size() != b.size()) { return false; }
        for(::std::size_t i{}; i != a.size(); ++i)
        {
            auto const ca{a[i] == u8'_' ? u8'-' : a[i]};
            auto const cb{b[i] == u8'_' ? u8'-' : b[i]};
            if(ca != cb) { return false; }
        }
        return true;
    }

    [[nodiscard]] inline constexpr ::std::size_t parser_limit_index(option_view name) noexcept
    {
        for(::std::size_t i{}; i != ::std::size(parser_counts); ++i)
        { if(policy_token_equals(name, parser_counts[i].name)) { return i; } }
        return ::std::size(parser_counts);
    }
    inline constexpr auto parser_input_index{parser_limit_index(u8"input-bytes")};
    static_assert(parser_input_index < ::std::size(parser_counts));

    // Use the resolved module policy for both live and projected update contracts.
    template<typename Append> inline void visit_measured_parser_limits(parameters snapshot, Append append)
    {
        namespace parser_limits = ::uwvm2::parser::wasm::standard::wasm1::features;
        auto& limits{features::wasm_binfmt_ver1_wasm1_parameter(snapshot.binfmt1_para).parser_limit};
        auto const bodies{parser_limits::effective_code_body_limits(snapshot.binfmt1_para)};
        limits.max_input_bytes = ::uwvm2::utils::allocator::resource::parser_input_limit(limits.max_input_bytes);
        limits.max_type_metadata_bytes = parser_limits::type_storage_limit(snapshot.binfmt1_para);
        limits.max_section_storage_bytes = parser_limits::section_storage_limit(snapshot.binfmt1_para);
        limits.max_function_body_bytes = bodies.function_bytes;
        limits.max_module_code_bytes = bodies.module_bytes;
        for(auto const& setting : parser_counts) { append(setting.get(snapshot)); }
    }

    struct initializer_setting
    {
        option_view name;
        ::std::size_t init_limits::* member;
        ::std::size_t const* process_limit;
        [[nodiscard]] ::std::size_t effective(init_limits const& limits) const noexcept
        { return (::std::min)(limits.*member, *process_limit); }
    };
    inline constexpr initializer_setting initializer_settings[]{
#define UWVM_INITIALIZER_COUNT(name, field) {u8"init." name, &init_limits::field, &::uwvm2::uwvm::runtime::initializer::initializer_limit.max_##field}
        UWVM_INITIALIZER_COUNT("imported-functions", imported_functions),
        UWVM_INITIALIZER_COUNT("imported-tables", imported_tables),
        UWVM_INITIALIZER_COUNT("imported-memories", imported_memories),
        UWVM_INITIALIZER_COUNT("imported-globals", imported_globals),
        UWVM_INITIALIZER_COUNT("imported-tags", imported_tags),
        UWVM_INITIALIZER_COUNT("local-defined-functions", local_defined_functions),
        UWVM_INITIALIZER_COUNT("local-defined-codes", local_defined_codes),
        UWVM_INITIALIZER_COUNT("local-defined-tables", local_defined_tables),
        UWVM_INITIALIZER_COUNT("local-defined-memories", local_defined_memories),
        UWVM_INITIALIZER_COUNT("local-defined-globals", local_defined_globals),
        UWVM_INITIALIZER_COUNT("local-defined-tags", local_defined_tags),
        UWVM_INITIALIZER_COUNT("local-defined-elements", local_defined_elements),
        UWVM_INITIALIZER_COUNT("local-defined-datas", local_defined_datas),
        UWVM_INITIALIZER_COUNT("element-expressions", element_expressions),
#undef UWVM_INITIALIZER_COUNT
        {u8"init.allocation-bytes", &init_limits::allocation_bytes, &::uwvm2::utils::allocator::resource::initializer_allocation_bytes},
    };

    struct layer
    {
        ::std::array<::std::optional<bool>, ::std::size(feature_settings)> features{};
        ::std::array<::std::optional<::std::size_t>, ::std::size(parser_counts)> counts{};
        ::std::array<::std::optional<::std::size_t>, ::std::size(initializer_settings)> limits{};
        ::std::optional<baseline> preset{};
        ::std::optional<::uwvm2::uwvm::wasm::type::module_memory_limit_t> memory_pages{};
        ::std::optional<::std::uint_least64_t> memory_reservation_bytes{};
        runtime_mode::module_translation_policy translation{};
        ::std::optional<memtag_mode> memtag{};
        ::std::optional<backend> default_backend{};
    };

    inline layer global{};
    struct group_policy { layer settings{}; bool has_members{}; bool has_settings{}; };
    inline named_map<group_policy> groups{};
    inline named_map<layer> singles{};
    inline named_map<owned_name> membership{};
    inline named_map<bool> global_modules{};
    using backend_overrides = ::uwvm2::utils::container::unordered_flat_map<::std::size_t, backend>;
    inline named_map<backend_overrides> owner_backends{};
    inline named_map<backend_overrides> memory_backends{};
    using memtag_overrides = ::uwvm2::utils::container::unordered_flat_map<::std::size_t, memtag_mode>;
    inline named_map<memtag_overrides> memory_modes{};
    using memory_page_overrides = ::uwvm2::utils::container::unordered_flat_map<::std::size_t, ::uwvm2::uwvm::wasm::type::module_memory_limit_t>;
    inline named_map<memory_page_overrides> memory_page_limits{};
    using memory_reservation_overrides = ::uwvm2::utils::container::unordered_flat_map<::std::size_t, ::std::uint_least64_t>;
    inline named_map<memory_reservation_overrides> memory_reservations{};

    enum class scope_bind_status : unsigned
    {
        ok,
        duplicate,
        conflict_global,
        conflict_group,
        conflict_single
    };

    enum class policy_set_status : unsigned
    {
        ok,
        unknown_key,
        invalid_value,
        duplicate_setting
    };

    [[nodiscard]] inline constexpr bool is_legal_policy_name(name_view value) noexcept
    {
        if(value.empty()) { return false; }
        auto const [pos, err]{features::handle_text_format(features::wasm_binfmt_ver1_text_format_wapper, value.cbegin(), value.cend())};
        return pos == value.cend() && err == ::uwvm2::utils::utf::utf_error_code::success;
    }

    [[nodiscard]] inline scope_bind_status bind_global_module_detailed(name_view module) noexcept
    {
        if(membership.contains(module)) { return scope_bind_status::conflict_group; }
        if(singles.contains(module)) { return scope_bind_status::conflict_single; }
        return global_modules.try_emplace(owned_name{module}, true).second ? scope_bind_status::ok : scope_bind_status::duplicate;
    }

    [[nodiscard]] inline bool bind_global_module(name_view module) noexcept
    {
        return bind_global_module_detailed(module) == scope_bind_status::ok;
    }

    [[nodiscard]] inline scope_bind_status bind_group_module_detailed(name_view group, name_view module) noexcept
    {
        if(global_modules.contains(module)) { return scope_bind_status::conflict_global; }
        if(!membership.try_emplace(owned_name{module}, owned_name{group}).second) { return scope_bind_status::duplicate; }
        groups.try_emplace(owned_name{group}).first->second.has_members = true;
        return scope_bind_status::ok;
    }

    [[nodiscard]] inline bool bind_group_module(name_view group, name_view module) noexcept
    {
        return bind_group_module_detailed(group, module) == scope_bind_status::ok;
    }

    [[nodiscard]] inline scope_bind_status open_single_module_detailed(name_view module, layer*& out) noexcept
    {
        if(global_modules.contains(module)) { out = nullptr; return scope_bind_status::conflict_global; }
        out = ::std::addressof(singles.try_emplace(owned_name{module}).first->second);
        return scope_bind_status::ok;
    }

    [[nodiscard]] inline layer* open_single_module(name_view module) noexcept
    {
        layer* out{};
        return open_single_module_detailed(module, out) == scope_bind_status::ok ? out : nullptr;
    }

    [[nodiscard]] inline constexpr ::std::optional<backend> parse_backend(option_view name) noexcept
    {
        if(name == u8"software") { return backend::software; }
        if(name == u8"auto") { return backend::automatic; }
        if(name == u8"arm-mte") { return backend::arm_mte; }
        if(name == u8"x86-mtt") { return backend::x86_mtt; }
        return {};
    }

    [[nodiscard]] inline constexpr ::std::optional<::std::size_t> parse_count(option_view value) noexcept
    {
        if(value.empty()) { return {}; }
        for(auto ch : value) { if(ch < u8'0' || ch > u8'9') { return {}; } }
        ::std::size_t number{};
        auto const parsed{::fast_io::parse_by_scan(value.data(), value.data() + value.size(), number)};
        if(parsed.code != ::fast_io::parse_code::ok || parsed.iter != value.data() + value.size()) { return {}; }
        return number;
    }

    [[nodiscard]] inline constexpr ::std::optional<::std::uint_least64_t> parse_u64(option_view value) noexcept
    {
        if(value.empty()) { return {}; }
        for(auto ch : value) { if(ch < u8'0' || ch > u8'9') { return {}; } }
        ::std::uint_least64_t number{};
        auto const parsed{::fast_io::parse_by_scan(value.data(), value.data() + value.size(), number)};
        if(parsed.code != ::fast_io::parse_code::ok || parsed.iter != value.data() + value.size()) { return {}; }
        return number;
    }

    [[nodiscard]] inline constexpr ::std::optional<::std::uint_least64_t> parse_memory_reservation_bytes(option_view value) noexcept
    {
        namespace reservation = ::uwvm2::object::memory::linear::mmap_reservation;
        auto const parsed{parse_u64(value)};
        if(!parsed || *parsed == 0u || *parsed > reservation::hard_limit(reservation::host_bits)) { return {}; }
        return parsed;
    }

    [[nodiscard]] inline constexpr ::std::optional<::uwvm2::uwvm::wasm::type::module_memory_limit_t> parse_memory_pages(option_view value) noexcept
    {
        auto const separator{value.find(u8':')};
        auto const minimum{parse_count(value.substr(0uz, separator))};
        if(!minimum) { return {}; }
        ::uwvm2::uwvm::wasm::type::module_memory_limit_t pages{.min = *minimum};
        if(separator != option_view::npos)
        {
            auto const maximum{parse_count(value.substr(separator + 1uz))};
            if(!maximum || *maximum < *minimum) { return {}; }
            pages.max = *maximum;
            pages.present_max = true;
        }
        return pages;
    }

    [[nodiscard]] inline constexpr bool parse_compile_threads(option_view value,
                                                              runtime_mode::runtime_compile_threads_policy_t& policy_out,
                                                              runtime_mode::runtime_compile_threads_type& count_out,
                                                              bool& max_offset_out) noexcept
    {
        using policy_t = runtime_mode::runtime_compile_threads_policy_t;
        using threads_t = runtime_mode::runtime_compile_threads_type;
        max_offset_out = false;
        count_out = 0;
        if(value == u8"default") { policy_out = policy_t::default_policy; return true; }
        if(value == u8"aggressive") { policy_out = policy_t::aggressive; return true; }
        constexpr option_view max_prefix{u8"max-"};
        if(value.starts_with(max_prefix))
        {
            auto const offset{parse_u64(value.substr(max_prefix.size()))};
            constexpr auto max_signed{static_cast<::std::uint_least64_t>((::std::numeric_limits<threads_t>::max)())};
            if(!offset || *offset > max_signed) { return false; }
            policy_out = policy_t::numeric;
            count_out = -static_cast<threads_t>(*offset);
            max_offset_out = true;
            return true;
        }
        if(value.empty()) { return false; }
        auto const start_idx{value.front() == u8'-' ? 1uz : 0uz};
        if(start_idx >= value.size()) { return false; }
        for(::std::size_t i{start_idx}; i != value.size(); ++i)
        { if(value[i] < u8'0' || value[i] > u8'9') { return false; } }
        threads_t parsed{};
        auto const [next, err]{::fast_io::parse_by_scan(value.data(), value.data() + value.size(), parsed)};
        if(err != ::fast_io::parse_code::ok || next != value.data() + value.size()) { return false; }
        policy_out = policy_t::numeric;
        count_out = parsed;
        return true;
    }

    [[nodiscard]] inline constexpr bool parse_scheduling_policy(option_view value,
                                                                runtime_mode::runtime_scheduling_policy_t& policy_out,
                                                                ::std::size_t& size_out) noexcept
    {
        using sched_t = runtime_mode::runtime_scheduling_policy_t;
        auto const colon{value.find(u8':')};
        if(colon == option_view::npos) { return false; }
        auto const mode_name{value.substr(0uz, colon)};
        auto const count{parse_count(value.substr(colon + 1uz))};
        if(!count || *count == 0uz) { return false; }
        if(policy_token_equals(mode_name, u8"func_count")) { policy_out = sched_t::function_count; size_out = *count; return true; }
        if(policy_token_equals(mode_name, u8"code_size")) { policy_out = sched_t::code_size; size_out = *count; return true; }
        return false;
    }

    [[nodiscard]] inline constexpr policy_set_status set_count_detailed(::std::optional<::std::size_t>& field, option_view value) noexcept
    {
        if(field) { return policy_set_status::duplicate_setting; }
        field = parse_count(value);
        return field.has_value() ? policy_set_status::ok : policy_set_status::invalid_value;
    }

    [[nodiscard]] inline constexpr bool set_count(::std::optional<::std::size_t>& field, option_view value) noexcept
    {
        return set_count_detailed(field, value) == policy_set_status::ok;
    }

    template<typename T>
    [[nodiscard]] inline constexpr policy_set_status set_enum_detailed(::std::optional<T>& target, option_view value,
        ::std::initializer_list<::std::pair<option_view, T>> choices) noexcept
    {
        if(target) { return policy_set_status::duplicate_setting; }
        for(auto const& [name, choice] : choices)
        { if(value == name) { target = choice; return policy_set_status::ok; } }
        return policy_set_status::invalid_value;
    }

    template<typename T>
    [[nodiscard]] inline constexpr bool set_enum(::std::optional<T>& target, option_view value,
        ::std::initializer_list<::std::pair<option_view, T>> choices) noexcept
    {
        return set_enum_detailed(target, value, choices) == policy_set_status::ok;
    }

    [[nodiscard]] inline constexpr policy_set_status set_memtag_mode_detailed(::std::optional<memtag_mode>& target, option_view value) noexcept
    {
        return set_enum_detailed(target, value, {{u8"checked", memtag_mode::checked},
            {u8"unchecked", memtag_mode::unchecked}, {u8"no", memtag_mode::disabled}});
    }

    [[nodiscard]] inline constexpr bool set_memtag_mode(::std::optional<memtag_mode>& target, option_view value) noexcept
    {
        return set_memtag_mode_detailed(target, value) == policy_set_status::ok;
    }

    [[nodiscard]] inline constexpr policy_set_status set_detailed(layer& target, option_view key, option_view value) noexcept
    {
        constexpr option_view parser_prefix{u8"parser.limit."};
        if(key.starts_with(parser_prefix))
        {
            auto const i{parser_limit_index(key.substr(parser_prefix.size()))};
            if(i == ::std::size(parser_counts)) { return policy_set_status::unknown_key; }
            return set_count_detailed(target.counts[i], value);
        }
        for(::std::size_t i{}; i != ::std::size(initializer_settings); ++i)
        {
            auto const setting{initializer_settings[i]};
            if(key != setting.name) { continue; }
            if(target.limits[i]) { return policy_set_status::duplicate_setting; }
            auto const parsed{parse_count(value)};
            if(!parsed ||
               (setting.member == &init_limits::allocation_bytes &&
                *parsed > static_cast<::std::size_t>((::std::numeric_limits<::std::ptrdiff_t>::max)())))
            { return policy_set_status::invalid_value; }
            target.limits[i] = *parsed;
            return policy_set_status::ok;
        }
        if(key == u8"runtime.memory-pages")
        {
            if(target.memory_pages) { return policy_set_status::duplicate_setting; }
            target.memory_pages = parse_memory_pages(value);
            return target.memory_pages.has_value() ? policy_set_status::ok : policy_set_status::invalid_value;
        }
        if(key == u8"runtime.memory-reservation-bytes")
        {
            if(target.memory_reservation_bytes) { return policy_set_status::duplicate_setting; }
            target.memory_reservation_bytes = parse_memory_reservation_bytes(value);
            return target.memory_reservation_bytes.has_value() ? policy_set_status::ok : policy_set_status::invalid_value;
        }
        if(key == u8"runtime.compile-threads")
        {
            if(target.translation.compile_threads_policy) { return policy_set_status::duplicate_setting; }
            runtime_mode::runtime_compile_threads_policy_t pol{};
            runtime_mode::runtime_compile_threads_type cnt{};
            bool max_off{};
            if(!parse_compile_threads(value, pol, cnt, max_off)) { return policy_set_status::invalid_value; }
            target.translation.compile_threads_policy = pol;
            target.translation.compile_threads_count = cnt;
            target.translation.compile_threads_max_offset = max_off;
            return policy_set_status::ok;
        }
        if(key == u8"runtime.scheduling-policy")
        {
            if(target.translation.scheduling_policy) { return policy_set_status::duplicate_setting; }
            runtime_mode::runtime_scheduling_policy_t pol{};
            ::std::size_t sz{};
            if(!parse_scheduling_policy(value, pol, sz)) { return policy_set_status::invalid_value; }
            target.translation.scheduling_policy = pol;
            target.translation.scheduling_size = sz;
            return policy_set_status::ok;
        }
        if(key == u8"parser.baseline")
        {
            return set_enum_detailed(target.preset, value, {{u8"mvp", baseline::direct_mvp}, {u8"wasm1p1", baseline::direct_wasm1p1},
                {u8"wasm2", baseline::direct_wasm2}, {u8"wasm3", baseline::direct_wasm3}});
        }
#if defined(UWVM_RUNTIME_UWVM_INTERPRETER) && defined(UWVM_ENABLE_UWVM_INT_LOOP_UNWIND)
        if(key == u8"runtime.interpreter.loop-unwind-max-size") { return set_count_detailed(target.translation.loop_unwind_max_size, value); }
#endif
#if defined(UWVM_RUNTIME_UWVM_INTERPRETER) && defined(UWVM_ENABLE_UWVM_INT_COMBINE_OPS)
        if(key == u8"runtime.interpreter.opcode-combine")
        {
            using level = runtime_mode::runtime_uwvm_int_opcode_conbination_level_t;
            return set_enum_detailed(target.translation.opcode_combine, value, {{u8"disable", level::disable}, {u8"soft", level::soft},
# if defined(UWVM_ENABLE_UWVM_INT_HEAVY_COMBINE_OPS)
                {u8"heavy", level::heavy},
# endif
# if defined(UWVM_ENABLE_UWVM_INT_EXTRA_HEAVY_COMBINE_OPS)
                {u8"extra", level::extra},
# endif
            });
        }
#endif
#if defined(UWVM_RUNTIME_LLVM_JIT)
        if(key == u8"runtime.llvm.policy")
        {
            using strategy = runtime_mode::runtime_llvm_jit_policy_t;
            return set_enum_detailed(target.translation.llvm_policy, value, {{u8"default", strategy::default_policy}, {u8"debug", strategy::debug},
                {u8"fast-compile", strategy::fast_compile}, {u8"balanced", strategy::balanced}, {u8"max", strategy::max}});
        }
        if(key == u8"runtime.llvm.full-policy")
        {
            using strategy = runtime_mode::runtime_llvm_jit_full_policy_t;
            return set_enum_detailed(target.translation.llvm_full_policy, value, {{u8"auto", strategy::auto_policy}, {u8"debug", strategy::debug},
                {u8"legacy-light", strategy::legacy_light}, {u8"pb-o1", strategy::passbuilder_o1},
                {u8"pb-o2", strategy::passbuilder_o2}, {u8"pb-o3", strategy::passbuilder_o3}});
        }
#endif
        if(key == u8"runtime.memtag-backend")
        {
            if(target.default_backend) { return policy_set_status::duplicate_setting; }
            target.default_backend = parse_backend(value);
            return target.default_backend.has_value() ? policy_set_status::ok : policy_set_status::invalid_value;
        }
        if(key == u8"runtime.memtag")
        {
            return set_memtag_mode_detailed(target.memtag, value);
        }
        auto flag = [value](::std::optional<bool>& field) noexcept -> policy_set_status
        {
            if(field.has_value()) { return policy_set_status::duplicate_setting; }
            if(value != u8"on" && value != u8"off") { return policy_set_status::invalid_value; }
            field = (value == u8"on");
            return policy_set_status::ok;
        };
#if defined(UWVM_RUNTIME_LLVM_JIT)
        if(key == u8"runtime.llvm.cache") { return flag(target.translation.llvm_cache); }
#endif
#if defined(UWVM_RUNTIME_UWVM_INTERPRETER) && defined(UWVM_ENABLE_UWVM_INT_LOOP_UNWIND)
        if(key == u8"runtime.interpreter.loop-unwind") { return flag(target.translation.loop_unwind); }
#endif
#if defined(UWVM_RUNTIME_UWVM_INTERPRETER) && defined(UWVM_ENABLE_UWVM_INT_COMBINE_OPS) && defined(UWVM_ENABLE_UWVM_INT_DELAY_LOCAL_SOFT)
        if(key == u8"runtime.interpreter.delay-local") { return flag(target.translation.delay_local); }
#endif
#if defined(UWVM_RUNTIME_UWVM_INTERPRETER) && defined(UWVM_ENABLE_UWVM_INT_INSTRUCTION_REORDER)
        if(key == u8"runtime.interpreter.instruction-reorder") { return flag(target.translation.instruction_reorder); }
#endif
        if(key == u8"parser.NonTrapping-float-to-int")
        {
            key = u8"parser.nontrapping-float-to-int";
        }
        for(::std::size_t i{}; i != ::std::size(feature_settings); ++i)
        {
            if(feature_settings[i].name != key) { continue; }
            return flag(target.features[i]);
        }
        return policy_set_status::unknown_key;
    }

    [[nodiscard]] inline constexpr bool set(layer& target, option_view key, option_view value) noexcept
    {
        return set_detailed(target, key, value) == policy_set_status::ok;
    }

    inline constexpr void apply(layer const& from, ::uwvm2::uwvm::wasm::type::wasm_parameter_t& to) noexcept
    {
        auto& parser{::uwvm2::uwvm::wasm::feature::wasm_binfmt_ver1_wasm1p1_parameter(to.binfmt1_para)};
        if(from.preset)
        {
            auto const selected{*from.preset};
            parser.explicit_feature_mvp = selected == baseline::direct_mvp;
            parser.explicit_feature_wasm1p1 = selected == baseline::direct_wasm1p1;
            parser.explicit_feature_wasm2 = selected == baseline::direct_wasm2;
            parser.explicit_feature_wasm3 = selected == baseline::direct_wasm3;
            wasm1p1::apply_feature_baseline(parser, selected);
        }
        for(::std::size_t i{}; i != ::std::size(feature_settings); ++i)
        {
            auto const override{from.features[i]};
            if(!override) { continue; }
            auto const& feature{feature_settings[i]};
            parser.*feature.disabled = !*override;
            if(feature.disabled == &parser_policy::disable_multi_value) { parser.controllable_allow_multi_result_vector = !*override; }
            if(feature.disabled == &parser_policy::disable_multiple_tables) { parser.controllable_allow_multi_table = !*override; }
            if(feature.explicit_on) { parser.*feature.explicit_on = *override; parser.*feature.explicit_off = !*override; }
        }
        for(::std::size_t i{}; i != ::std::size(parser_counts); ++i)
        { if(from.counts[i]) { parser_counts[i].get(to) = *from.counts[i]; } }
        for(::std::size_t i{}; i != ::std::size(initializer_settings); ++i)
        { if(from.limits[i]) { to.initializer_limits.*initializer_settings[i].member = *from.limits[i]; } }
        if(from.translation.compile_threads_policy)
        {
            to.translation.compile_threads_policy = from.translation.compile_threads_policy;
            to.translation.compile_threads_count = from.translation.compile_threads_count;
            to.translation.compile_threads_max_offset = from.translation.compile_threads_max_offset;
        }
        if(from.translation.scheduling_policy)
        {
            to.translation.scheduling_policy = from.translation.scheduling_policy;
            to.translation.scheduling_size = from.translation.scheduling_size;
        }
#if defined(UWVM_RUNTIME_UWVM_INTERPRETER)
        if(from.translation.loop_unwind) { to.translation.loop_unwind = from.translation.loop_unwind; }
        if(from.translation.loop_unwind_max_size) { to.translation.loop_unwind_max_size = from.translation.loop_unwind_max_size; }
        if(from.translation.opcode_combine) { to.translation.opcode_combine = from.translation.opcode_combine; }
        if(from.translation.delay_local) { to.translation.delay_local = from.translation.delay_local; }
        if(from.translation.instruction_reorder) { to.translation.instruction_reorder = from.translation.instruction_reorder; }
#endif
#if defined(UWVM_RUNTIME_LLVM_JIT)
        if(from.translation.llvm_policy) { to.translation.llvm_policy = from.translation.llvm_policy; }
        if(from.translation.llvm_full_policy) { to.translation.llvm_full_policy = from.translation.llvm_full_policy; }
        if(from.translation.llvm_cache) { to.translation.llvm_cache = from.translation.llvm_cache; }
#endif
        if(from.memory_pages) { to.memory_pages = from.memory_pages; }
        if(from.memory_reservation_bytes) { to.memory_reservation_bytes = from.memory_reservation_bytes; }
        if(from.memtag) { to.memory_policy.mode = *from.memtag; }
        if(from.default_backend) { to.memory_policy.backend = *from.default_backend; }
    }

    template<typename Visit> inline constexpr void visit_layers(name_view module, Visit visit) noexcept
    {
        visit(global);
        if(global_modules.contains(module)) { return; }
        if(auto member{membership.find(module)}; member != membership.end())
        {
            if(auto group{groups.find(member->second)}; group != groups.end()) { visit(group->second.settings); }
        }
        if(auto single{singles.find(module)}; single != singles.end()) { visit(single->second); }
    }

    inline constexpr void resolve(name_view module, ::uwvm2::uwvm::wasm::type::wasm_parameter_t& parameters) noexcept
    {
        visit_layers(module, [&](layer const& selected) { apply(selected, parameters); });
        parameters.resolve_module_policy = false;
    }

    [[nodiscard]] inline constexpr backend resolve_backend(name_view module, ::std::size_t local_index, backend inherited) noexcept
    {
        if(auto owner{owner_backends.find(module)}; owner != owner_backends.end())
        {
            auto requested{owner->second.find(local_index)};
            if(requested != owner->second.end()) { return requested->second; }
        }
        return inherited;
    }

    [[nodiscard]] inline constexpr backend resolve_owner_backend(name_view module,
                                                                 ::std::size_t local_index,
                                                                 ::std::size_t memory_index,
                                                                 backend inherited) noexcept
    {
        if(auto owner{owner_backends.find(module)}; owner != owner_backends.end())
        {
            auto requested{owner->second.find(local_index)};
            if(requested != owner->second.end()) { return requested->second; }
        }
        if(memory_index != (::std::numeric_limits<::std::size_t>::max)())
        {
            if(auto mod{memory_backends.find(module)}; mod != memory_backends.end())
            {
                auto requested{mod->second.find(memory_index)};
                if(requested != mod->second.end()) { return requested->second; }
            }
        }
        return inherited;
    }

    [[nodiscard]] inline constexpr memtag_mode resolve_memory_mode(name_view module, ::std::size_t memory_index, memtag_mode inherited) noexcept
    {
        if(auto mod{memory_modes.find(module)}; mod != memory_modes.end())
        {
            auto requested{mod->second.find(memory_index)};
            if(requested != mod->second.end()) { return requested->second; }
        }
        return inherited;
    }

    [[nodiscard]] inline constexpr ::uwvm2::uwvm::wasm::type::module_memory_limit_t const*
        resolve_memory_pages(name_view module, ::std::size_t memory_index) noexcept
    {
        if(auto mod{memory_page_limits.find(module)}; mod != memory_page_limits.end())
        {
            auto requested{mod->second.find(memory_index)};
            if(requested != mod->second.end()) { return ::std::addressof(requested->second); }
        }
        return nullptr;
    }

    [[nodiscard]] inline constexpr ::std::uint_least64_t const*
        resolve_memory_reservation(name_view module, ::std::size_t memory_index) noexcept
    {
        if(auto mod{memory_reservations.find(module)}; mod != memory_reservations.end())
        {
            auto requested{mod->second.find(memory_index)};
            if(requested != mod->second.end()) { return ::std::addressof(requested->second); }
        }
        return nullptr;
    }
}

#ifndef UWVM_MODULE
# include <uwvm2/uwvm/runtime/macro/pop_macros.h>
#endif
