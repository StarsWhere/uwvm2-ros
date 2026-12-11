// Private ADM bulk operations use the same stable owner and active byte
// length as scalar accesses. Keep the diagnostic bridge for failed proofs
// and for shared, hardware-tagged, provider or debugger-managed accesses.

[[nodiscard]] inline bool can_emit_llvm_jit_private_bulk(runtime_local_func_llvm_jit_emit_state_t const& state) noexcept
{
    auto const& info{state.selected_memory_access_info};
    if(info.memory_p == nullptr || info.direct_memory_is_shared || info.stable_memory_begin == nullptr ||
       info.stable_memory_length_p == nullptr || info.stable_memory_reserved_span_bytes == 0uz ||
       state.emit_debug_safe_points || threaded_host_emission_scope::selected()) { return false; }

    namespace mt = ::uwvm2::extension::memtag;
    auto const& shadow{info.memory_p->memtag_shadow};
    if(shadow.ignored_bits() == 0u || shadow.shared() || shadow.hardware_selected() ||
       mt::pure_asynchronous_requested() || (mt::asymmetric_requested() && !mt::software_asymmetric_fast_trap()) ||
       mt::hardware_checked_access_requested()) { return false; }
    if(!shadow.enabled() || !state.current_memory_executes_memtag()) { return true; }
    auto const maximum{shadow.maximum_memory_bytes()};
    auto const extent{maximum / 16u + (maximum % 16u != 0u)};
    return !mt::logging_requested() && shadow.stable_address() && shadow.tag_data() != nullptr &&
        extent != 0u && extent <= SIZE_MAX;
}

inline void llvm_jit_private_bulk_move(::std::byte* destination, ::std::byte const* source, ::std::size_t bytes) noexcept
{
    if(bytes != 0uz) { ::std::memmove(destination, source, bytes); }
}

inline void llvm_jit_private_bulk_fill(::std::byte* destination, ::std::uint32_t value, ::std::size_t bytes) noexcept
{
    if(bytes != 0uz) { ::std::memset(destination, static_cast<unsigned char>(value), bytes); }
}

// Both endpoints have passed the full-width data bounds check. The owner
// commits this private shadow before publishing the acquired data length.
[[nodiscard]] inline bool llvm_jit_private_bulk_tags_match(::std::uint8_t const* tags, ::std::size_t offset,
    ::std::size_t bytes, ::std::uint8_t expected) noexcept
{
    auto const first{offset >> 4u};
    auto const last{(offset + bytes - 1u) >> 4u};
    return ::uwvm2::extension::memtag::shadow_view<::std::uint64_t>::matches_committed_private_tags(
        {tags + first, last - first + 1u}, expected);
}

[[nodiscard]] inline ::std::uint32_t llvm_jit_private_bulk_checked_move(::std::byte* base, ::std::uint8_t const* tags,
    ::std::size_t destination, ::std::size_t source, ::std::size_t bytes, ::std::uint32_t colors) noexcept
{
    if(bytes == 0uz) { return 1u; }
    namespace mt = ::uwvm2::extension::memtag;
    bool const check_src{!(mt::store_only_requested() && !mt::logging_requested())};
    if(!llvm_jit_private_bulk_tags_match(tags, destination, bytes, static_cast<::std::uint8_t>(colors & 15u)) ||
       (check_src && !llvm_jit_private_bulk_tags_match(tags, source, bytes, static_cast<::std::uint8_t>(colors >> 4u)))) { return 0u; }
    ::std::memmove(base + destination, base + source, bytes);
    return 1u;
}

[[nodiscard]] inline ::std::uint32_t llvm_jit_private_bulk_checked_fill(::std::byte* base, ::std::uint8_t const* tags,
    ::std::size_t destination, ::std::uint32_t value, ::std::size_t bytes, ::std::uint32_t color) noexcept
{
    if(bytes == 0uz) { return 1u; }
    if(!llvm_jit_private_bulk_tags_match(tags, destination, bytes, static_cast<::std::uint8_t>(color))) { return 0u; }
    ::std::memset(base + destination, static_cast<unsigned char>(value), bytes);
    return 1u;
}

// A short span touches at most five granules. Cover them with words from
// the two ends so no load extends beyond the range. Reads stay volatile
// because the shadow symbol includes the uncommitted reservation.
[[nodiscard]] inline ::llvm::Value* emit_llvm_jit_private_bulk_tag_mismatch(::llvm::IRBuilder<>& b,
    ::llvm::Value* tags, ::llvm::Value* offset, ::llvm::Value* expected, unsigned bytes) noexcept
{
    auto* const first{b.CreateLShr(offset, 4u)};
    auto const check_word{[&](::llvm::Value* index, unsigned count) noexcept
    {
        auto* const type{b.getIntNTy(count * 8u)};
        auto* const address{b.CreateGEP(b.getInt8Ty(), tags, index)};
        auto* const stored{b.CreateAlignedLoad(type, address, ::llvm::Align{1u}, true)};
        auto const multiplier{UINT32_C(0x01010101) >> ((4u - count) * 8u)};
        auto* const repeated{b.CreateMul(b.CreateZExtOrTrunc(expected, type), ::llvm::ConstantInt::get(type, multiplier))};
        return b.CreateICmpNE(stored, repeated);
    }};
    unsigned low_min{}, low_max{15u};
    if((bytes - 1u) % 16u != 0u && llvm_jit_has_no_phi_dependencies(offset))
    {
        auto const known{::llvm::computeKnownBits(offset, b.GetInsertBlock()->getModule()->getDataLayout())};
        low_min = static_cast<unsigned>(known.One.getZExtValue() & 15u);
        low_max = static_cast<unsigned>(~known.Zero.getZExtValue() & 15u);
    }
    auto const guaranteed{1u + (low_min + bytes - 1u) / 16u};
    auto const possible{1u + (low_max + bytes - 1u) / 16u};
    auto const head_width{guaranteed >= 4u ? 4u : guaranteed >= 2u ? 2u : 1u};
    auto* const head{check_word(first, head_width)};
    auto const tail_width{possible - head_width};
    if(tail_width == 0u) { return head; }

    auto* const type{offset->getType()};
    auto* const tail{guaranteed == possible ? b.CreateAdd(first, ::llvm::ConstantInt::get(type, head_width)) :
        b.CreateLShr(b.CreateAdd(offset, ::llvm::ConstantInt::get(type, bytes - 1u - (tail_width - 1u) * 16u)), 4u)};
    return b.CreateOr(head, check_word(tail, tail_width));
}

template<bool Copy>
[[nodiscard]] inline bool emit_llvm_jit_private_bulk(runtime_local_func_llvm_jit_emit_state_t& state,
    ::llvm::Value* destination, ::llvm::Value* source_or_fill, ::llvm::Value* length, ::llvm::function_ref<bool()> emit_slow) noexcept
{
    auto& b{*state.ir_builder};
    auto const& info{state.selected_memory_access_info};
    auto const& shadow{info.memory_p->memtag_shadow};
    auto const module{state.local_func_storage_ptr->runtime_module_ptr};
    auto const name{::uwvm2::utils::container::u8concat_uwvm(get_llvm_runtime_module_symbol_prefix(*module), u8"_memory",
        state.current_memory_index, u8"_begin")};
    auto* const base{get_llvm_external_host_byte_span_pointer(b, reinterpret_cast<::std::uintptr_t>(info.stable_memory_begin),
        info.stable_memory_reserved_span_bytes, ::uwvm2::utils::container::u8string_view{name.data(), name.size()})};
    auto* const live_length{emit_llvm_jit_memory_length(state, true)};
    if(base == nullptr || live_length == nullptr) { return false; }

    auto* const mask{b.getInt64(shadow.address_mask())};
    auto const offset{[&](::llvm::Value* operand) noexcept
    {
        return b.CreateAnd(b.CreateZExtOrTrunc(operand, b.getInt64Ty()), mask, "memory.bulk.offset");
    }};
    auto* const destination_offset{offset(destination)};
    ::llvm::Value* source_offset{};
    if constexpr(Copy) { source_offset = offset(source_or_fill); }
    auto* const bytes{b.CreateZExtOrTrunc(length, b.getInt64Ty())};
    auto* const limit{b.CreateZExtOrTrunc(live_length, b.getInt64Ty())};
    auto* const last_start{b.CreateSub(limit, bytes, "memory.bulk.last_start")};
    auto* outside{b.CreateOr(b.CreateICmpUGT(bytes, limit), b.CreateICmpUGT(destination_offset, last_start))};
    if constexpr(Copy) { outside = b.CreateOr(outside, b.CreateICmpUGT(source_offset, last_start)); }

    auto const constant{::llvm::dyn_cast<::llvm::ConstantInt>(length)};
    bool const empty{constant != nullptr && constant->isZero()};
    auto* const function{b.GetInsertBlock()->getParent()};
    auto* const slow{::llvm::BasicBlock::Create(b.getContext(), "memory.bulk.slow", function)};
    auto* const done{::llvm::BasicBlock::Create(b.getContext(), "memory.bulk.done", function)};
    auto* const access{empty ? done : ::llvm::BasicBlock::Create(b.getContext(), "memory.bulk.access", function)};
    b.CreateCondBr(outside, slow, access, ::llvm::MDBuilder{b.getContext()}.createBranchWeights(1u, 256u));
    b.SetInsertPoint(slow);
    // The slow edge retains the original raw operands, trap ordering and fault
    // diagnostics. Both ranges must pass before the first byte is written.
    if(!emit_slow()) { return false; }
    b.CreateBr(done);
    if(!empty)
    {
        b.SetInsertPoint(access);
        auto* const native{live_length->getType()};
        auto* const native_destination{b.CreateZExtOrTrunc(destination_offset, native)};
        auto* const native_source{Copy ? b.CreateZExtOrTrunc(source_offset, native) : source_or_fill};
        bool const checked{shadow.enabled() && state.current_memory_executes_memtag()};
        unsigned const max_inline_bytes{checked ? 64u : 32u};
        bool const short_transfer{constant != nullptr && constant->getZExtValue() <= max_inline_bytes};
        if(checked)
        {
            auto const maximum{shadow.maximum_memory_bytes()};
            auto* const tags{get_llvm_jit_memtag_shadow_pointer(state, *module, shadow, maximum / 16u + (maximum % 16u != 0u))};
            if(tags == nullptr) { return false; }
            auto const color{[&](::llvm::Value* raw) noexcept
            {
                return b.CreateAnd(b.CreateZExtOrTrunc(b.CreateLShr(raw, shadow.tag_start_bit()), b.getInt32Ty()),
                    b.getInt32(15u), "memory.bulk.color");
            }};
            auto* const destination_color{color(destination)};
            auto* const source_color{Copy ? color(source_or_fill) : nullptr};
            auto* const weights{::llvm::MDBuilder{b.getContext()}.createBranchWeights(1u, 2000u)};
            if(short_transfer)
            {
                auto const count{static_cast<unsigned>(constant->getZExtValue())};
                auto* mismatch{emit_llvm_jit_private_bulk_tag_mismatch(b, tags, native_destination, destination_color, count)};
                if constexpr(Copy)
                {
                    if(!(::uwvm2::extension::memtag::store_only_requested() &&
                         !::uwvm2::extension::memtag::logging_requested()))
                    {
                        mismatch = b.CreateOr(mismatch,
                            emit_llvm_jit_private_bulk_tag_mismatch(b, tags, native_source, source_color, count));
                    }
                }
                auto* const transfer{::llvm::BasicBlock::Create(b.getContext(), "memory.bulk.checked", function)};
                b.CreateCondBr(mismatch, slow, transfer, weights);
                b.SetInsertPoint(transfer);
            }
            else
            {
                constexpr auto transfer{[]() noexcept
                {
                    if constexpr(Copy) { return &llvm_jit_private_bulk_checked_move; }
                    else { return &llvm_jit_private_bulk_checked_fill; }
                }()};
                auto* const colors{Copy ? b.CreateOr(destination_color, b.CreateShl(source_color, 4u)) : destination_color};
                auto* const signature{::llvm::FunctionType::get(b.getInt32Ty(),
                    {b.getPtrTy(), b.getPtrTy(), native, native_source->getType(), native, b.getInt32Ty()}, false)};
                auto* const helper{get_llvm_runtime_bridge_function_symbol_value<transfer>(b, signature)};
                if(helper == nullptr) { return false; }
                auto* const transferred{apply_llvm_jit_host_calling_conv(b.CreateCall(signature, helper,
                    {base, tags, native_destination, native_source, b.CreateZExtOrTrunc(bytes, native), colors}))};
                b.CreateCondBr(b.CreateICmpEQ(transferred, b.getInt32(0u)), slow, done, weights);
                b.SetInsertPoint(done);
                return true;
            }
        }

        auto* const target{b.CreateGEP(b.getInt8Ty(), base, native_destination)};
        auto* const input{Copy ? b.CreateGEP(b.getInt8Ty(), base, native_source) : native_source};
        auto* const native_bytes{b.CreateZExtOrTrunc(bytes, native)};

        if(short_transfer)
        {
            // Let the native target select the register width and instruction
            // sequence. Keep the access below the bounds and shadow proofs.
            auto const align{::llvm::Align{1u}};
            if constexpr(Copy)
            {
                auto const* dst{::llvm::dyn_cast<::llvm::ConstantInt>(destination_offset)};
                auto const* src{::llvm::dyn_cast<::llvm::ConstantInt>(source_offset)};
                bool disjoint{};
                if(dst != nullptr && src != nullptr)
                {
                    auto const d{dst->getZExtValue()};
                    auto const s{src->getZExtValue()};
                    disjoint = ((::std::max)(d,s) - (::std::min)(d,s)) >= constant->getZExtValue();
                }
                if(disjoint) { b.CreateMemCpyInline(target, align, input, align, native_bytes, true); }
                else { b.CreateMemMove(target, align, input, align, native_bytes, true); }
            }
            else { b.CreateMemSet(target, b.CreateTrunc(input, b.getInt8Ty()), native_bytes, align, true); }
        }
        else
        {
            constexpr auto transfer{[]() noexcept
            {
                if constexpr(Copy) { return &llvm_jit_private_bulk_move; }
                else { return &llvm_jit_private_bulk_fill; }
            }()};
            auto* const signature{::llvm::FunctionType::get(b.getVoidTy(), {b.getPtrTy(), input->getType(), native}, false)};
            auto* const helper{get_llvm_runtime_bridge_function_symbol_value<transfer>(b, signature)};
            if(helper == nullptr) { return false; }
            apply_llvm_jit_host_calling_conv(b.CreateCall(signature, helper, {target, input, native_bytes}));
        }
        b.CreateBr(done);
    }
    b.SetInsertPoint(done);
    return true;
}
