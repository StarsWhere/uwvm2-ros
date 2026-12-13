#include <uwvm2/runtime/compiler/shared/mmap_fault_landing_feature.h>
// Shared scalar/SIMD address lowering. A raw pointer is formed only after its reservation or bounds proof.
// Only an immutable declared minimum is a lifetime-safe bound: a grown size may
// shrink on checkpoint restore. Imported/provider memories keep minimum zero.
// This proof does not assume any host access width is atomic or naturally aligned.
[[nodiscard]] inline bool llvm_jit_address_span_within_minimum(
    ::llvm::Value* address, ::std::uint64_t static_offset, ::std::size_t access_size,
    ::std::uint64_t minimum, ::llvm::DataLayout const& layout) noexcept
{
    if(address == nullptr || access_size == 0uz || minimum == 0u ||
       (!address->getType()->isIntegerTy(32u) && !address->getType()->isIntegerTy(64u))) { return false; }
    auto const span_fits{[&](::std::uint64_t maximum) constexpr noexcept
    {
        return maximum <= minimum && static_offset <= minimum - maximum &&
            access_size <= minimum - maximum - static_offset;
    }};
    // An AND with a constant is bounded by that constant for every input,
    // including loop parameters whose incoming edges have yet to be emitted.
    if(auto const* binary{::llvm::dyn_cast<::llvm::BinaryOperator>(address)};
       binary != nullptr && binary->getOpcode() == ::llvm::Instruction::And)
    {
        for(auto const& operand : binary->operands())
        {
            if(auto const* mask{::llvm::dyn_cast<::llvm::ConstantInt>(operand.get())};
               mask != nullptr && span_fits(mask->getZExtValue())) { return true; }
        }
    }
    if(!llvm_jit_has_no_phi_dependencies(address)) { return false; }
    // This is an unsigned, conservative upper bound. Unknown bits stay one;
    // no assumption is made from memarg alignment, a current grown length,
    // profile data, or a pointer tag. In particular it reasons through the
    // original low address bits preserved by memtag.load/random lowering.
    return span_fits(::llvm::computeKnownBits(address, layout).getMaxValue().getZExtValue());
}

[[nodiscard]] inline bool llvm_jit_memory_span_within_declared_minimum(
    runtime_memory_access_info_t const& info, ::llvm::Value* address,
    ::std::uint64_t static_offset, ::std::size_t access_size) noexcept
{
    if(address == nullptr ||
       (!address->getType()->isIntegerTy(32u) && !address->getType()->isIntegerTy(64u))) { return false; }
    auto const instruction{::llvm::dyn_cast<::llvm::Instruction>(address)};
    // Constants need no data layout. For other values use their real module,
    // never infer native pointer width from the Wasm address type.
    if(auto const constant{::llvm::dyn_cast<::llvm::ConstantInt>(address)})
    {
        auto const maximum{constant->getZExtValue()};
        auto const minimum{info.declared_minimum_byte_length};
        return access_size != 0uz && maximum <= minimum && static_offset <= minimum-maximum &&
            access_size <= minimum-maximum-static_offset;
    }
    if(instruction == nullptr || instruction->getModule() == nullptr) { return false; }
    return llvm_jit_address_span_within_minimum(address, static_offset, access_size,
        info.declared_minimum_byte_length, instruction->getModule()->getDataLayout());
}


enum class llvm_jit_memory_protection
{
    software,
    partial_guard,
    guarded_base,
    full_wasm32_guard,
    full_adm_guard,
    masked_length
};

// Memory32 and memory64 share atomic alignment and value lowering. Alignment
// uses only the low address bits; the address emitter separately proves the
// complete 33/65-bit sum before forming a native pointer.
[[nodiscard]] inline bool emit_llvm_jit_atomic_alignment(::llvm::IRBuilder<>& b, ::llvm::Value* address,
    ::std::uint64_t offset, ::std::size_t bytes) noexcept
{
    if(address == nullptr || (!address->getType()->isIntegerTy(32u) && !address->getType()->isIntegerTy(64u)) ||
       (bytes != 1uz && bytes != 2uz && bytes != 4uz && bytes != 8uz)) { return false; }
    auto const type{address->getType()};
    if(type->isIntegerTy(32u) && offset > 0xffff'ffffull) { return false; }
    if(bytes != 1uz)
    {
        auto const effective{b.CreateAdd(address, ::llvm::ConstantInt::get(type, offset))};
        auto const misaligned{b.CreateICmpNE(b.CreateAnd(effective, ::llvm::ConstantInt::get(type, bytes - 1uz)), ::llvm::ConstantInt::get(type, 0u))};
        emit_llvm_conditional_trap(*b.GetInsertBlock()->getModule(), b, misaligned, ::uwvm2::runtime::lib::llvm_jit_trap_kind::unaligned_atomic);
    }
    return true;
}

// Guest atomics are observable even when their returned value is dropped.
// In particular, a neutral RMW may still fault in the mmap guard. LLVM may
// otherwise reduce it to an unused atomic load and then remove that load.
// Keep the access itself volatile, while retaining the required SC ordering.
// pointer borrows the result of the complete address/bounds and dynamic
// alignment proofs. These helpers never form a host pointer from Wasm bits.
[[nodiscard]] inline ::llvm::Value* emit_llvm_jit_atomic_load(::llvm::IRBuilder<>& b, ::llvm::Value* pointer,
    ::std::size_t bytes, ::llvm::IntegerType* result_type) noexcept
{
    if(pointer == nullptr || result_type == nullptr || (bytes != 1uz && bytes != 2uz && bytes != 4uz && bytes != 8uz) ||
       (result_type->getBitWidth() != 32u && result_type->getBitWidth() != 64u) || bytes * 8uz > result_type->getBitWidth()) { return nullptr; }
    auto const loaded{b.CreateLoad(b.getIntNTy(static_cast<unsigned>(bytes * 8uz)), pointer, "atomic.load")};
    loaded->setAtomic(::llvm::AtomicOrdering::SequentiallyConsistent);
    loaded->setVolatile(true);
    loaded->setAlignment(::llvm::Align{bytes});
    ::llvm::Value* value{loaded}; // borrows the newly created, function-owned IR node
    if(bytes != 1uz && b.GetInsertBlock()->getModule()->getDataLayout().isBigEndian())
    { value = b.CreateUnaryIntrinsic(::llvm::Intrinsic::bswap, value); }
    // value now borrows the endian-adjusted node, with the same checked width.
    return b.CreateZExtOrTrunc(value, result_type);
}

[[nodiscard]] inline bool emit_llvm_jit_atomic_store(::llvm::IRBuilder<>& b, ::llvm::Value* pointer,
    ::std::size_t bytes, ::llvm::Value* input) noexcept
{
    if(pointer == nullptr || input == nullptr || (bytes != 1uz && bytes != 2uz && bytes != 4uz && bytes != 8uz) ||
       (!input->getType()->isIntegerTy(32u) && !input->getType()->isIntegerTy(64u)) || bytes * 8uz > input->getType()->getIntegerBitWidth()) { return false; }
    auto value{b.CreateTruncOrBitCast(input, b.getIntNTy(static_cast<unsigned>(bytes * 8uz)))};
    // value borrows the function-owned truncated operand; narrow stores wrap.
    if(bytes != 1uz && b.GetInsertBlock()->getModule()->getDataLayout().isBigEndian())
    { value = b.CreateUnaryIntrinsic(::llvm::Intrinsic::bswap, value); }
    // value now borrows the endian-adjusted operand; pointer retains both proofs.
    auto const stored{b.CreateStore(value, pointer)};
    stored->setAtomic(::llvm::AtomicOrdering::SequentiallyConsistent);
    stored->setVolatile(true);
    stored->setAlignment(::llvm::Align{bytes});
    return true;
}

// Shared memory32/memory64 RMW lowering. The caller has established the
// full effective-address range and natural alignment before passing pointer.
// Operand narrowing is Wasm wrapping; every old result is zero-extended.
[[nodiscard]] inline ::llvm::Value* emit_llvm_jit_atomic_rmw(::llvm::IRBuilder<>& b, ::llvm::Value* pointer,
    ::uwvm2::runtime::compiler::shared::wasm_threads::atomic_rmw_operation operation,
    ::std::size_t bytes, ::llvm::Value* input, ::llvm::Value* expected_input = nullptr) noexcept
{
    using atomic_rmw_operation = ::uwvm2::runtime::compiler::shared::wasm_threads::atomic_rmw_operation;
    if(pointer == nullptr || input == nullptr || (bytes != 1uz && bytes != 2uz && bytes != 4uz && bytes != 8uz) ||
       (!input->getType()->isIntegerTy(32u) && !input->getType()->isIntegerTy(64u)) || bytes * 8uz > input->getType()->getIntegerBitWidth() ||
       operation > atomic_rmw_operation::compare_exchange) { return nullptr; }
    if(operation == atomic_rmw_operation::compare_exchange &&
       (expected_input == nullptr || expected_input->getType() != input->getType())) { return nullptr; }
    auto const result_type{input->getType()};
    auto const access_type{b.getIntNTy(static_cast<unsigned>(bytes * 8uz))};
    auto const operand{b.CreateTruncOrBitCast(input, access_type)};
    bool const swap{bytes != 1uz && b.GetInsertBlock()->getModule()->getDataLayout().isBigEndian()};
    auto endian{[&](::llvm::Value* value) noexcept -> ::llvm::Value*
    { return swap ? b.CreateUnaryIntrinsic(::llvm::Intrinsic::bswap, value) : value; }};
    ::llvm::Value* old{};
    if(operation == atomic_rmw_operation::compare_exchange)
    {
        auto const expected{b.CreateTruncOrBitCast(expected_input, access_type)};
        auto const exchanged{b.CreateAtomicCmpXchg(pointer, endian(expected), endian(operand), ::llvm::Align{bytes},
            ::llvm::AtomicOrdering::SequentiallyConsistent, ::llvm::AtomicOrdering::SequentiallyConsistent)};
        exchanged->setWeak(false);
        exchanged->setVolatile(true);
        old = b.CreateExtractValue(exchanged, 0u);
        // old is the checked atomic instruction's first result, owned by this IR function.
    }
    else if(swap && (operation == atomic_rmw_operation::add ||
                     operation == atomic_rmw_operation::sub))
    {
        // Native addition does not commute with endian reversal.
        // Retry a strong CAS, recomputing guest arithmetic from the observed value.
        auto const initial{b.CreateLoad(access_type, pointer, "atomic.rmw.initial")};
        initial->setAtomic(::llvm::AtomicOrdering::SequentiallyConsistent);
        initial->setVolatile(true);
        initial->setAlignment(::llvm::Align{bytes});
        auto const entry{b.GetInsertBlock()};
        auto const function{entry->getParent()};
        auto const loop{::llvm::BasicBlock::Create(b.getContext(), "atomic.rmw.retry", function)};
        auto const done{::llvm::BasicBlock::Create(b.getContext(), "atomic.rmw.done", function)};
        b.CreateBr(loop);
        b.SetInsertPoint(loop);
        auto const observed{b.CreatePHI(access_type, 2u, "atomic.rmw.observed")};
        observed->addIncoming(initial, entry);
        auto const guest{endian(observed)};
        auto const next{operation == atomic_rmw_operation::add ?
            b.CreateAdd(guest, operand) : b.CreateSub(guest, operand)};
        auto const exchanged{b.CreateAtomicCmpXchg(pointer, observed, endian(next), ::llvm::Align{bytes},
            ::llvm::AtomicOrdering::SequentiallyConsistent, ::llvm::AtomicOrdering::SequentiallyConsistent)};
        exchanged->setWeak(false);
        exchanged->setVolatile(true);
        old = b.CreateExtractValue(exchanged, 0u);
        // old borrows this iteration's observed native bit pattern.
        observed->addIncoming(old, loop);
        b.CreateCondBr(b.CreateExtractValue(exchanged, 1u), done, loop);
        b.SetInsertPoint(done);
    }
    else
    {
        ::llvm::AtomicRMWInst::BinOp native_operation{};
        switch(operation)
        {
            case atomic_rmw_operation::add: native_operation = ::llvm::AtomicRMWInst::Add; break;
            case atomic_rmw_operation::sub: native_operation = ::llvm::AtomicRMWInst::Sub; break;
            case atomic_rmw_operation::and_: native_operation = ::llvm::AtomicRMWInst::And; break;
            case atomic_rmw_operation::or_: native_operation = ::llvm::AtomicRMWInst::Or; break;
            case atomic_rmw_operation::xor_: native_operation = ::llvm::AtomicRMWInst::Xor; break;
            case atomic_rmw_operation::exchange: native_operation = ::llvm::AtomicRMWInst::Xchg; break;
            default: return nullptr;
        }
        auto const updated{b.CreateAtomicRMW(native_operation, pointer, endian(operand), ::llvm::Align{bytes},
            ::llvm::AtomicOrdering::SequentiallyConsistent)};
        updated->setVolatile(true);
        old = updated;
        // old is the new atomic IR instruction's original-memory result.
    }
    return b.CreateZExtOrTrunc(endian(old), result_type);
}

// A faulting unaligned store may modify its in-bounds prefix on ARM/AArch64/PPC (and a legalized vector store
// may be several machine stores on any target). Wasm requires bounds failure BEFORE any byte is written.
// Only a store crossing a linear-memory page boundary can straddle the grow-only committed prefix. Probe its
// last byte first, with volatile ordering against the actual volatile store. Known-aligned accesses fold this
// entire diamond away; other page-local stores still perform one access and never load the memory length.
inline void emit_llvm_jit_guarded_store_preflight(::llvm::IRBuilder<>& b, ::llvm::Value* pointer,
    ::llvm::Value* effective_offset, ::std::size_t access_size, unsigned page_log2) noexcept
{
    if(access_size <= 1uz) { return; }
    auto function{b.GetInsertBlock()->getParent()};
    auto probe{::llvm::BasicBlock::Create(b.getContext(), "memory.store.cross_page", function)};
    auto cont{::llvm::BasicBlock::Create(b.getContext(), "memory.store.ready", function)};
    auto offset_type{effective_offset->getType()};
    auto constant{[&](::std::uint64_t x) { return ::llvm::ConstantInt::get(offset_type, x); }};
    auto page{::std::uint64_t{1u} << page_log2};
    auto crosses{access_size > page ? b.getTrue() : b.CreateICmpUGT(
        b.CreateAnd(effective_offset, constant(page - 1u)), constant(page - access_size))};
    b.CreateCondBr(crosses, probe, cont);
    b.SetInsertPoint(probe);
    auto last{b.CreateGEP(b.getInt8Ty(), pointer, b.getInt64(access_size - 1uz))};
    auto load{b.CreateLoad(b.getInt8Ty(), last, "memory.store.last_byte")};
    load->setVolatile(true);
    load->setAlignment(::llvm::Align{1u});
    b.CreateBr(cont);
    b.SetInsertPoint(cont);
}

template <typename LoadLength>
[[nodiscard]] inline ::llvm::Value* emit_llvm_jit_memory_address(
    ::llvm::IRBuilder<>& b, ::llvm::Value* base, ::llvm::Value* address,
    ::std::uint64_t static_offset, ::std::size_t access_size,
    llvm_jit_memory_protection protection, ::std::uint64_t partial_limit, LoadLength&& load_length,
    ::std::size_t memory_index = 0uz, ::std::uint64_t declared_minimum = 0u,
    ::std::uint64_t committed_base_limit = 0u) noexcept
{
    if(base == nullptr || address == nullptr || !address->getType()->isIntegerTy() || access_size == 0uz) { return nullptr; }
    auto address_bits{address->getType()->getIntegerBitWidth()};
    if(address_bits != 32u && address_bits != 64u) { return nullptr; }
    auto& module{*b.GetInsertBlock()->getModule()};
    auto pointer_bits{module.getDataLayout().getPointerSizeInBits()};
    if(pointer_bits != 32u && pointer_bits != 64u) { return nullptr; }

    if(address_bits == 32u && static_offset > 0xffffffffull) { return nullptr; } // Never truncate an invalid memory32 memarg.
    bool const masked_nuw{protection == llvm_jit_memory_protection::masked_length};
    auto dynamic{b.CreateZExtOrTrunc(address, b.getInt64Ty())};
    auto offset{b.CreateAdd(dynamic, b.getInt64(static_offset), "memory.effective", masked_nuw)};

#if defined(UWVM_SUPPORT_MMAP)
    constexpr auto guard_width{::uwvm2::object::memory::linear::mmap_guard_max_access_size};
#else
    constexpr ::std::size_t guard_width{};
#endif
    if((protection != llvm_jit_memory_protection::masked_length && access_size > guard_width) ||
       (protection == llvm_jit_memory_protection::full_wasm32_guard && (address_bits != 32u || pointer_bits != 64u)))
    { protection = llvm_jit_memory_protection::software; }

    // The reservation already includes room for the widest supported access
    // after its last eligible start. For memory64, base + imm < limit in
    // mathematical integers iff imm < limit and base < limit - imm.
    // A carry can never satisfy this unsigned base comparison.
    auto const guard_base_limit{protection == llvm_jit_memory_protection::guarded_base ? partial_limit :
        (static_offset < partial_limit ? partial_limit - static_offset : 0u)};
    if(protection == llvm_jit_memory_protection::partial_guard && address_bits == 64u && guard_base_limit == 0u)
    { protection = llvm_jit_memory_protection::software; }
    bool const proved_guard{address_bits == 64u &&
        (protection == llvm_jit_memory_protection::guarded_base || protection == llvm_jit_memory_protection::partial_guard) &&
        llvm_jit_address_span_within_minimum(address, 0u, 1u, guard_base_limit, module.getDataLayout())};

    auto const check{[&]() noexcept -> bool
    {
        // Only the owner's immutable declared minimum can remove a bounds
        // read. Shared growth, checkpoint restore and calls cannot invalidate
        // that minimum. Imported/provider owners supply zero and keep checks.
        // Tag proofs below are independent and are never removed by this test.
        if((pointer_bits == 64u || declared_minimum <= 0xffff'ffffull) &&
           llvm_jit_address_span_within_minimum(address, static_offset, access_size,
               declared_minimum, module.getDataLayout())) { return true; }
        // The owner committed its declared minimum before execution. An
        // access wholly in that prefix needs no publication from a grow.
        // Emit both the live length and its owner binding in the grown-suffix
        // block. Some targets materialize the binding with a volatile load.
        auto* const start=b.GetInsertBlock();
        auto* const live=committed_base_limit ?
            ::llvm::BasicBlock::Create(b.getContext(),"memory.grown.length",start->getParent()) : nullptr;
        if(live) { b.SetInsertPoint(live); }
        auto length{load_length()};
        if(length == nullptr) { return false; }
        // The native memory extent is size_t. Reject an inconsistent bridge ABI
        // before using its range as a proof for a narrower host pointer.
        if(!length->getType()->isIntegerTy(pointer_bits)) { return false; }
        auto length64{b.CreateZExtOrTrunc(length, b.getInt64Ty())};
        auto width{b.getInt64(access_size)};
        ::llvm::Value* overflow{};
        ::llvm::Value* outside{};
        if(protection == llvm_jit_memory_protection::masked_length)
        {
            // The complete mask + immediate + width fits u64. Compare the
            // exclusive end to the live byte count, including sub-OS-page tails.
            auto end{b.CreateAdd(offset, width, "memory.end", /*HasNUW=*/true)};
            outside=b.CreateICmpUGT(end,length64);
        }
        else
        {
            overflow=address_bits == 32u ? b.CreateICmpUGT(offset, b.getInt64(0xffffffffull)) :
                b.CreateICmpULT(offset, dynamic, "memory.carry");
            if(live)
            {
                // The complete static span fits the committed minimum, so
                // subtracting its tail from the live length cannot underflow.
                auto const tail=static_offset+access_size-1u;
                auto* const start_limit=tail ? b.CreateNUWSub(length64,b.getInt64(tail)) : length64;
                outside=b.CreateICmpUGE(dynamic,start_limit);
                if(address_bits==32u && static_offset)outside=b.CreateOr(overflow,outside);
            }
            else
            {
                auto small{b.CreateICmpULT(length64, width)};
                outside=b.CreateOr(overflow,b.CreateOr(small,b.CreateICmpUGT(offset,b.CreateSub(length64,width))));
            }
        }
        emit_llvm_conditional_memory_out_of_bounds_trap(module,b,outside,memory_index,static_offset,offset,overflow,length,access_size);
        if(live)
        {
            auto* const ready=b.GetInsertBlock();
            if(protection==llvm_jit_memory_protection::software)
                live->getTerminator()->setMetadata("uwvm.threaded.scalar.bounds",::llvm::MDNode::get(b.getContext(),{}));
            b.SetInsertPoint(start);
            b.CreateCondBr(b.CreateICmpULT(dynamic,b.getInt64(committed_base_limit)),ready,live,
                ::llvm::MDBuilder{b.getContext()}.createBranchWeights(8u,1u));
            b.SetInsertPoint(ready);
        }
        return true;
    }};
    if(protection == llvm_jit_memory_protection::software || protection == llvm_jit_memory_protection::masked_length)
    {
        if(!check()) { return nullptr; }
    }
    else if(protection == llvm_jit_memory_protection::guarded_base && !proved_guard)
    {
        // The caller proved that every base below this exclusive threshold
        // leaves the entire memarg inside this mmap. The guard handles current
        // length changes. A base at or above the threshold can only trap, even if
        // the 65-bit effective address would wrap back into the reservation.
        auto function{b.GetInsertBlock()->getParent()};
        auto trap{::llvm::BasicBlock::Create(b.getContext(), "memory.oob.trap", function)};
        auto cont{::llvm::BasicBlock::Create(b.getContext(), "memory.partial.cont", function)};
        b.CreateCondBr(b.CreateICmpUGE(dynamic, b.getInt64(partial_limit)), trap, cont);
        b.SetInsertPoint(trap);
        auto length{load_length()};
        if(length == nullptr || !length->getType()->isIntegerTy(pointer_bits)) { return nullptr; }
        emit_llvm_memory_out_of_bounds_trap(b, memory_index, static_offset, offset,
            b.CreateICmpULT(offset, dynamic), length, access_size);
        b.CreateUnreachable();
        b.SetInsertPoint(cont);
    }
    else if(protection == llvm_jit_memory_protection::partial_guard && !proved_guard)
    {
        auto function{b.GetInsertBlock()->getParent()};
        auto slow{::llvm::BasicBlock::Create(b.getContext(), "memory.partial.check", function)};
        auto cont{::llvm::BasicBlock::Create(b.getContext(), "memory.partial.cont", function)};
        auto outside{address_bits == 64u ? b.CreateICmpUGE(dynamic, b.getInt64(guard_base_limit)) :
            b.CreateICmpUGE(offset, b.getInt64((::std::min)(partial_limit, UINT64_C(1) << 32u)))};
        b.CreateCondBr(outside, slow, cont);
        b.SetInsertPoint(slow);
        if(!check()) { return nullptr; }
        b.CreateBr(cont);
        b.SetInsertPoint(cont);
    }
    // The full memory32 reservation owns every u32+u32 offset plus the largest supported access. No length load,
    // carry test, or software branch is emitted on that path. Never mark the deliberately guard-addressable GEP inbounds.
    // [base ... committed/reserved extent) | outside host object
    //          ^^ offset: software bounds prove the complete access fits size_t;
    // partial guards prove offset < their host-representable reservation limit.
    // Only now may memory64 on ISA32 discard high bits, which the proof made zero.
    auto index{b.CreateZExtOrTrunc(offset, b.getIntNTy(pointer_bits))};
    return b.CreateGEP(b.getInt8Ty(), base, index, "memory.addr");
}

[[nodiscard]] inline ::llvm::Value* emit_llvm_jit_memory_length(runtime_local_func_llvm_jit_emit_state_t& state, bool bounds_only = false) noexcept
{
    auto& info{state.selected_memory_access_info};
    auto module{state.local_func_storage_ptr->runtime_module_ptr};
    if(module == nullptr || info.memory_p == nullptr) { return nullptr; }
    auto& b{*state.ir_builder};
    auto type{b.getIntNTy(static_cast<unsigned>(sizeof(::std::uintptr_t) * CHAR_BIT))};
    auto const slot{reinterpret_cast<::std::uintptr_t>(info.stable_memory_length_p)};
    auto name{::uwvm2::utils::container::u8concat_uwvm(get_llvm_runtime_module_symbol_prefix(*module), u8"_memory", state.current_memory_index, u8"_length")};
    auto pointer{get_llvm_external_host_object_pointer(b, slot, type, ::uwvm2::utils::container::u8string_view{name.data(), name.size()})};
    if(pointer == nullptr) { return nullptr; }
    auto load{b.CreateLoad(type, pointer, "memory.length")};
    load->setAlignment(::llvm::Align{alignof(::std::uintptr_t)});
    load->setMetadata(::llvm::LLVMContext::MD_tbaa,
        get_llvm_jit_tbaa_access_tag(b.getContext(), "uwvm.tbaa.memory_length"));
    bool const private_owner{!info.direct_memory_is_shared && !info.memory_p->memtag_shadow.shared() &&
                             !threaded_host_emission_scope::selected()};
    if(!private_owner) { load->setAtomic(::llvm::AtomicOrdering::Acquire); }
    // Preserve the same immutable-owner lower bound through later LLVM
    // simplification. Locals/PHIs and tag recomposition can hide a provable
    // address range during initial emission. Range metadata removes redundant
    // comparisons once those expressions simplify; it does NOT turn an acquire
    // into a plain load or assert that memory cannot grow.
    if(info.declared_minimum_byte_length != 0uz)
    {
        load->setMetadata(::llvm::LLVMContext::MD_range, ::llvm::MDNode::get(b.getContext(), {
            ::llvm::ConstantAsMetadata::get(::llvm::ConstantInt::get(type,info.declared_minimum_byte_length)),
            ::llvm::ConstantAsMetadata::get(::llvm::ConstantInt::get(type,0u))}));
    }
    if constexpr(runtime_native_memory_t::can_mmap)
    {
        // Only a stable owner's internal bounds read may be discarded after
        // optimization proves that its current length is no longer used.
        // Version this private witness; memory.size and Guest atomic reads
        // never enter this path with bounds_only set.
        if(bounds_only && info.declared_minimum_byte_length != 0uz)
        {
            load->setMetadata("uwvm.bounds.minimum", ::llvm::MDNode::get(b.getContext(), {
                ::llvm::ConstantAsMetadata::get(b.getInt32(1u)),
                ::llvm::ConstantAsMetadata::get(::llvm::ConstantInt::get(type, info.declared_minimum_byte_length))}));
        }
    }
    return load;
}

// Native owner symbols are rebound for each instance when an AOT object is loaded.
[[nodiscard]] inline ::llvm::Value* get_llvm_jit_memtag_shadow_pointer(runtime_local_func_llvm_jit_emit_state_t& state,
    runtime_module_storage_t const& module,::uwvm2::extension::memtag::shadow_storage const& shadow,
    ::std::uint64_t extent) noexcept
{
    auto& b{*state.ir_builder};
    auto tag_name{::uwvm2::utils::container::u8concat_uwvm(get_llvm_runtime_module_symbol_prefix(module),
        u8"_memory",state.current_memory_index,u8"_memtag")};
    auto* const ptr{get_llvm_external_host_byte_span_pointer(b,reinterpret_cast<::std::uintptr_t>(shadow.tag_data()),
        static_cast<::std::size_t>(extent)+static_cast<::std::size_t>(shadow.has_private_tag_lookahead()),
        ::uwvm2::utils::container::u8string_view{tag_name.data(),tag_name.size()})};
    if(ptr != nullptr)
    {
        auto* const ir_mod{b.GetInsertBlock()->getModule()};
        auto& ctx{b.getContext()};
        ::llvm::GlobalVariable* key_gv{::llvm::dyn_cast<::llvm::GlobalVariable>(ptr->stripPointerCasts())};
        if(!key_gv)
        {
            if(auto* const li{::llvm::dyn_cast<::llvm::LoadInst>(ptr->stripPointerCasts())})
            { key_gv = ::llvm::dyn_cast<::llvm::GlobalVariable>(li->getPointerOperand()->stripPointerCasts()); }
            else if(auto* const itp{::llvm::dyn_cast<::llvm::IntToPtrInst>(ptr->stripPointerCasts())})
            {
                if(auto* const li2{::llvm::dyn_cast<::llvm::LoadInst>(itp->getOperand(0))})
                { key_gv = ::llvm::dyn_cast<::llvm::GlobalVariable>(li2->getPointerOperand()->stripPointerCasts()); }
            }
        }
        // Only record host_addr when cache-OFF owned_address already embeds it in IR (key_gv == nullptr);
        // cached builds key purely on key_gv so zero live host addresses enter cached metadata.
        ::std::uint64_t const host_addr_md{
            key_gv != nullptr ? UINT64_C(0) : static_cast<::std::uint64_t>(reinterpret_cast<::std::uintptr_t>(shadow.tag_data()))};
        ::std::uint64_t const byte_extent{
            static_cast<::std::uint64_t>(extent) + static_cast<::std::uint64_t>(shadow.has_private_tag_lookahead())};
        auto* const nmd{ir_mod->getOrInsertNamedMetadata("uwvm.memtag.shadow.descriptors")};
        bool already_recorded{};
        for(unsigned i{}, n{nmd->getNumOperands()}; i != n; ++i)
        {
            auto const* entry{nmd->getOperand(i)};
            if(!entry || entry->getNumOperands() < 6u) { continue; }
            auto const* egv{::llvm::mdconst::dyn_extract_or_null<::llvm::GlobalVariable>(entry->getOperand(0))};
            auto const* eaddr{::llvm::mdconst::dyn_extract_or_null<::llvm::ConstantInt>(entry->getOperand(1))};
            if((key_gv != nullptr && egv == key_gv) ||
               (key_gv == nullptr && egv == nullptr && eaddr != nullptr && eaddr->getZExtValue() == host_addr_md))
            {
                already_recorded = true;
                break;
            }
        }
        if(!already_recorded && (key_gv != nullptr || host_addr_md != 0u))
        {
            ::llvm::SmallVector<::llvm::Metadata*, 64> ext_mds{};
            if(shadow.enabled() && !shadow.shared() &&
               state.current_memory_index >= module.imported_memory_vec_storage.size() &&
               !::uwvm2::extension::memtag::pure_asynchronous_requested() &&
               !::uwvm2::extension::memtag::logging_requested())
            {
                constexpr ::std::size_t max_perm_extents{32768uz};
                shadow.allocation_directory().visit(0u, UINT64_MAX, [&](auto const& item) noexcept
                {
                    if(item.permanent && item.active && ext_mds.size() < max_perm_extents * 2uz)
                    {
                        ext_mds.push_back(::llvm::ConstantAsMetadata::get(b.getInt64(item.first)));
                        ext_mds.push_back(::llvm::ConstantAsMetadata::get(b.getInt64(item.last)));
                    }
                });
            }
            ::llvm::Metadata* const key_md{key_gv != nullptr
                ? static_cast<::llvm::Metadata*>(::llvm::ConstantAsMetadata::get(key_gv))
                : static_cast<::llvm::Metadata*>(::llvm::MDNode::get(ctx, {}))};
            auto* const perm_md{::llvm::MDNode::get(ctx, ext_mds)};
            nmd->addOperand(::llvm::MDNode::get(ctx, {
                key_md,
                ::llvm::ConstantAsMetadata::get(b.getInt64(host_addr_md)),
                ::llvm::ConstantAsMetadata::get(b.getInt64(byte_extent)),
                ::llvm::ConstantAsMetadata::get(b.getInt64(state.current_memory_index)),
                ::llvm::ConstantAsMetadata::get(b.getInt64(shadow.maximum_memory_bytes())),
                perm_md}));
            if(key_gv != nullptr && key_gv == ptr->stripPointerCasts())
            {
                key_gv->setMetadata("uwvm.memtag.shadow.memory_index", ::llvm::MDNode::get(ctx, {
                    ::llvm::ConstantAsMetadata::get(b.getInt64(state.current_memory_index))}));
                key_gv->setMetadata("uwvm.memtag.shadow.max_bytes", ::llvm::MDNode::get(ctx, {
                    ::llvm::ConstantAsMetadata::get(b.getInt64(shadow.maximum_memory_bytes()))}));
                if(!ext_mds.empty()) { key_gv->setMetadata("uwvm.memtag.shadow.permanent_extents", perm_md); }
            }
        }
    }
    return ptr;
}

// memtag.load reads the allocation tag even when the input pointer's tag
// differs. The owner publishes committed shadow before its acquired data length.
// The separate data-bounds trap survives even if LLVM discards an unused result.
[[nodiscard]] inline ::llvm::Value* emit_llvm_jit_private_memtag_load(
    runtime_local_func_llvm_jit_emit_state_t& state, ::llvm::Value* input) noexcept
{
    auto const& info{state.selected_memory_access_info};
    auto const& shadow{info.memory_p->memtag_shadow};
    auto const maximum{shadow.maximum_memory_bytes()};
    auto const extent{maximum/16u + (maximum%16u != 0u)};
    if(!shadow.stable_address() || !shadow.tag_data() ||
       !info.stable_memory_begin || !info.stable_memory_length_p || !extent || extent>SIZE_MAX) { return nullptr; }
    auto const& module{*state.local_func_storage_ptr->runtime_module_ptr};
    auto* const tags{get_llvm_jit_memtag_shadow_pointer(state,module,shadow,extent)};
    if(!tags) { return nullptr; }

    auto& b{*state.ir_builder};
    auto const geometry{shadow.geometry()};
    auto const address{b.CreateAnd(input,::llvm::ConstantInt::get(input->getType(),geometry.address_mask),"memtag.load.offset")};
    auto const wide_address{b.CreateZExtOrTrunc(address,b.getInt64Ty())};
    auto& ir_module{*b.GetInsertBlock()->getModule()};
    if(!llvm_jit_address_span_within_minimum(address,0u,1u,info.declared_minimum_byte_length,ir_module.getDataLayout()))
    {
        auto const length{emit_llvm_jit_memory_length(state,true)};
        if(!length) { return nullptr; }
        auto const outside{b.CreateICmpUGE(wide_address,b.CreateZExtOrTrunc(length,b.getInt64Ty()))};
        emit_llvm_conditional_memory_out_of_bounds_trap(ir_module,b,outside,info.memory_p->diagnostic_owner_memory_index,
            0u,wide_address,nullptr,length,1u);
    }
    auto const granule{b.CreateLShr(address,4u)};
    auto const index{b.CreateZExtOrTrunc(granule,b.getIntNTy(sizeof(::std::uintptr_t)*CHAR_BIT))};
    auto const stored{b.CreateLoad(b.getInt8Ty(),b.CreateGEP(b.getInt8Ty(),tags,index),"memtag.load.tag")};
    stored->setAlignment(::llvm::Align{1u});
    stored->setMetadata(::llvm::LLVMContext::MD_tbaa,
        get_llvm_jit_tbaa_access_tag(b.getContext(), "uwvm.tbaa.memtag_shadow"));
    bool const mark_perm{!shadow.shared() &&
        !::uwvm2::extension::memtag::pure_asynchronous_requested() &&
        !::uwvm2::extension::memtag::logging_requested()};
    if(mark_perm)
    {
        stored->setMetadata("uwvm.memtag.load.tag", ::llvm::MDNode::get(b.getContext(), {
            ::llvm::ConstantAsMetadata::get(b.getInt64(state.current_memory_index))}));
        if(state.current_memory_index >= module.imported_memory_vec_storage.size() &&
           state.checkpoint_plan == nullptr &&
           !state.emit_debug_safe_points &&
           !threaded_host_emission_scope::selected())
        {
            if(auto const* const addr_ci{::llvm::dyn_cast<::llvm::ConstantInt>(address)};
               addr_ci && addr_ci->getBitWidth() <= 64u &&
               addr_ci->getZExtValue() < info.declared_minimum_byte_length &&
               shadow.allocation_directory().is_permanent_active_granule(addr_ci->getZExtValue() >> 4u))
            {
                stored->setMetadata(::llvm::LLVMContext::MD_invariant_load, ::llvm::MDNode::get(b.getContext(), {}));
            }
        }
    }
    auto const clear{b.CreateAnd(input,::llvm::ConstantInt::get(input->getType(),~geometry.pointer_tag_mask))};
    auto* const tagged_ptr{b.CreateOr(clear,b.CreateShl(b.CreateZExt(stored,input->getType()),geometry.start_bit),"memtag.load.pointer")};
    if(mark_perm)
    {
        if(auto* const tagged_inst{::llvm::dyn_cast<::llvm::Instruction>(tagged_ptr)})
        {
            tagged_inst->setMetadata("uwvm.memtag.load.result", ::llvm::MDNode::get(b.getContext(), {
                ::llvm::ConstantAsMetadata::get(b.getInt64(state.current_memory_index)),
                ::llvm::ConstantAsMetadata::get(b.getInt64(geometry.start_bit))}));
        }
    }
    return tagged_ptr;
}

// Every raw base below limit has zero ADM bits and its complete memarg
// fits either a qualified guard or the committed minimum. Preserve the
// normal masked address and its exact bounds/diagnostics on the other edge.
template<typename MaskedAddress>
[[nodiscard]] inline ::llvm::Value* emit_llvm_jit_adm_raw_prefix(::llvm::IRBuilder<>& b,
    ::llvm::Value* base, ::llvm::Value* raw, ::std::uint64_t static_offset,
    ::std::uint64_t limit, MaskedAddress&& masked_address) noexcept
{
    if(limit == 0u) { return masked_address(); }
    if(base == nullptr || raw == nullptr || !raw->getType()->isIntegerTy(64u)) { return nullptr; }
    auto const function{b.GetInsertBlock()->getParent()};
    auto const fast{::llvm::BasicBlock::Create(b.getContext(), "memory.adm.raw", function)};
    auto const slow{::llvm::BasicBlock::Create(b.getContext(), "memory.adm.masked", function)};
    auto const ready{::llvm::BasicBlock::Create(b.getContext(), "memory.adm.ready", function)};
    b.CreateCondBr(b.CreateICmpULT(raw, b.getInt64(limit)), fast, slow,
        ::llvm::MDBuilder{b.getContext()}.createBranchWeights(8u, 1u));
    b.SetInsertPoint(fast);
    auto const offset{b.CreateAdd(raw, b.getInt64(static_offset))};
    auto const bits{function->getParent()->getDataLayout().getPointerSizeInBits()};
    auto const direct{b.CreateGEP(b.getInt8Ty(), base, b.CreateZExtOrTrunc(offset, b.getIntNTy(bits)))};
    b.CreateBr(ready);
    b.SetInsertPoint(slow);
    auto const masked{masked_address()};
    if(masked == nullptr) { return nullptr; }
    auto const bounded{b.GetInsertBlock()};
    b.CreateBr(ready);
    b.SetInsertPoint(ready);
    auto const result{b.CreatePHI(direct->getType(), 2u, "memory.adm.addr")};
    result->addIncoming(direct, fast);
    result->addIncoming(masked, bounded);
    return result;
}

[[nodiscard]] inline bool use_out_of_line_memtag_access(runtime_local_func_llvm_jit_emit_state_t const& state,
    bool shared_memory = true) noexcept
{
    if constexpr(sizeof(::std::uintptr_t) >= 8u)
    {
        if(!shared_memory) { return false; }
    }
    auto const* local{state.local_func_storage_ptr};
    // On 32-bit hosts, bound IR block expansion aggressively to preserve LLVM
    // address space; on 64-bit hosts, keep medium shared loops inline.
    constexpr ::std::size_t inline_body_limit{sizeof(::std::uintptr_t) == 4u ? (8uz << 10u) : (32uz << 10u)};
    return !state.emit_debug_safe_points && state.checkpoint_plan == nullptr && local != nullptr &&
           local->code_begin != nullptr && local->code_end != nullptr &&
           static_cast<::std::size_t>(local->code_end - local->code_begin) > inline_body_limit;
}

[[nodiscard]] inline ::llvm::Value* emit_llvm_jit_direct_memory_pointer(runtime_local_func_llvm_jit_emit_state_t& state,
    ::std::uint64_t static_offset, ::std::size_t access_size, ::llvm::Value* address, bool is_store = false, bool scalar = false) noexcept
{
    state.last_direct_pointer_software_bounded = false;
    if(state.ir_builder == nullptr || state.local_func_storage_ptr == nullptr) { return nullptr; }
    auto module{state.local_func_storage_ptr->runtime_module_ptr};
    if(module == nullptr) { return nullptr; }
    if(!state.selected_memory_access_info_resolved)
    {
        state.selected_memory_access_info = resolve_runtime_memory_access_info(*module, state.current_memory_index);
        state.selected_memory_access_info_resolved = true;
    }
    auto const& info{state.selected_memory_access_info};
    if(info.memory_p == nullptr) { return nullptr; } // Provider-owned accesses must keep their callback/lock lifetime.
    auto const& shadow{info.memory_p->memtag_shadow};
    bool const exec_memtag{state.current_memory_executes_memtag()};
    bool const checked{shadow.enabled() && exec_memtag};
    if(scalar && checked && !shadow.hardware_selected() && use_out_of_line_memtag_access(state, shadow.shared())) { return nullptr; }
    auto& b{*state.ir_builder};
    ::llvm::Value* base{};
    // An ordinary shared unchecked software access never reads shadow tags and
    // targets a stable mmap reservation, so it can use the direct ADM path
    // without acquiring the shared tag rwlock or splitting SIMD moves.
    if(info.memory_p->memtag_shadow.enabled() && info.memory_p->memtag_shadow.shared() &&
       (exec_memtag || shadow.hardware_selected()))
    {
        // Use the ordinary threaded ADM scalar lowering only for the private
        // compiler's exact single-worker data span. This endpoint never admits
        // a raw tag span, an atomic/SIMD opcode or a different memory owner.
        if(!scalar || exec_memtag)return nullptr;
        auto const serial=threaded_host_emission_scope::serial_scalar_base(b.GetInsertBlock()->getModule(),*module,
            reinterpret_cast<::std::uintptr_t>(info.memory_p),reinterpret_cast<::std::uintptr_t>(info.stable_memory_begin),
            info.stable_memory_reserved_span_bytes);
        if(!serial)return nullptr;
        base=get_llvm_host_pointer_value(b,serial,b.getPtrTy());
    }
    auto protection{llvm_jit_memory_protection::software};
    bool allow_fault_guard{};
    if(!base)
    {
        auto name{::uwvm2::utils::container::u8concat_uwvm(get_llvm_runtime_module_symbol_prefix(*module), u8"_memory", state.current_memory_index, u8"_begin")};
        base = get_llvm_external_host_byte_span_pointer(b, reinterpret_cast<::std::uintptr_t>(info.stable_memory_begin),
            info.stable_memory_reserved_span_bytes, ::uwvm2::utils::container::u8string_view{name.data(), name.size()});
    }
    // Instrumented Wasm failures must reach the cold runtime observer,
    // outside an OS signal handler. Ordinary JIT keeps its guard strategy.
    if(
#if defined(UWVM_ROS_ZERO_HOST_DEFAULTS) && !UWVM2_RUNTIME_HAS_LINUX_MMAP_FAULT_LANDING
       // These targets lack ordinary-context guard delivery. Preserve their
       // explicit bounds until the target's fault ABI is supported.
       false &&
#endif
       !state.emit_debug_safe_points && !threaded_host_emission_scope::selected() && !info.mmap_requires_dynamic_bounds)
    {
        allow_fault_guard = true;
        if(info.mmap_covers_wasm32_effective_domain) { protection = llvm_jit_memory_protection::full_wasm32_guard; }
        else if(info.mmap_partial_guard_limit != 0uz) { protection = llvm_jit_memory_protection::partial_guard; }
    }
    auto const raw_address{address};
    if(shadow.ignored_bits())
    {
        // Owner policy is immutable during execution. This is a C++ translation
        // branch, not a generated runtime flag check. Ordinary IR is unchanged.
        if((checked && access_size > 16u) ||
           address == nullptr || (!address->getType()->isIntegerTy(32u) && !address->getType()->isIntegerTy(64u)))
        { return nullptr; }
        auto const address64{address->getType()->isIntegerTy(64u)};
        if(info.memory_p->memtag_shadow.width() != (address64 ?
            ::uwvm2::extension::memtag::address_width::i64 : ::uwvm2::extension::memtag::address_width::i32))
        { return nullptr; }
        auto const mask{shadow.address_mask()};
        address = b.CreateAnd(address, ::llvm::ConstantInt::get(address->getType(), mask), "memory.untagged");
        if(allow_fault_guard && info.mmap_covers_adm_domain && static_offset <= mask &&
           ::uwvm2::extension::adm::masked_access_fits(mask,static_offset,access_size,info.stable_memory_reserved_span_bytes))
        { protection = llvm_jit_memory_protection::full_adm_guard; }
        else if(::uwvm2::extension::adm::masked_access_fits(mask,static_offset,access_size,UINT64_MAX))
        { protection = llvm_jit_memory_protection::masked_length; }
        else { protection = llvm_jit_memory_protection::software; }
    }
    auto partial_limit{info.mmap_partial_guard_limit};
    bool const fits_guard_tail{info.mmap_guard_covers_base_offset(static_offset)};
#if LLVM_VERSION_MAJOR >= 21
    auto const target_arch{b.GetInsertBlock()->getModule()->getTargetTriple().getArch()};
#else
    auto const target_arch{::llvm::Triple{b.GetInsertBlock()->getModule()->getTargetTriple()}.getArch()};
#endif
    bool x86_64_atomic_page_fault{target_arch == ::llvm::Triple::x86_64};
#if defined(__x86_64__) || defined(_M_X64)
    if(target_arch == ::llvm::Triple::UnknownArch) { x86_64_atomic_page_fault = true; }
#endif
    // A Wasm64 base below capacity and this static offset cannot leave the
    // protected prefix. Field accesses at different offsets can therefore
    // share one base comparison. On x86-64, single scalar stores (<= 8 bytes)
    // fault atomically before writing any byte when straddling a guard page,
    // so shared ADM16 scalar stores safely use guarded_base (avoiding the
    // atomic acquire length load). For private disabled/no ADM16, keep compact
    // functions (<= 64 KiB) on guarded_base + raw_prefix so O2/O3 loops retain
    // unmasked SCEV/SIMD induction variables, while giant VM dispatchers
    // (> 64 KiB) use masked_length to avoid +3 basic blocks per access.
    auto const* const local_adm_fn{state.local_func_storage_ptr};
    bool const compact_private_adm_fn{!shadow.enabled() && local_adm_fn != nullptr &&
        local_adm_fn->code_begin != nullptr && local_adm_fn->code_end != nullptr &&
        static_cast<::std::size_t>(local_adm_fn->code_end - local_adm_fn->code_begin) <= (64uz << 10u)};
    if(allow_fault_guard && !checked && (!shadow.enabled() || shadow.shared()) &&
       address != nullptr && address->getType()->isIntegerTy(64u) &&
       (protection == llvm_jit_memory_protection::partial_guard ||
        (protection == llvm_jit_memory_protection::masked_length &&
         (compact_private_adm_fn || info.direct_memory_is_shared || shadow.shared() || shadow.hardware_selected() || state.checkpoint_plan != nullptr) &&
         (!fits_guard_tail || !is_store || access_size == 1uz ||
          (shadow.shared() && x86_64_atomic_page_fault && access_size <= 8uz)))))
    {
        auto const limit{fits_guard_tail ? info.mmap_data_capacity : info.mmap_exact_base_limit(static_offset, access_size)};
        if(limit)
        {
            protection = llvm_jit_memory_protection::guarded_base;
            partial_limit = limit;
        }
    }
    ::std::uint64_t raw_prefix{};
#if defined(UWVM_SUPPORT_MMAP)
    if(allow_fault_guard && access_size != 0uz && access_size <= ::uwvm2::object::memory::linear::mmap_guard_max_access_size &&
       shadow.ignored_bits() && !shadow.enabled() &&
       raw_address->getType()->isIntegerTy(64u) && !::llvm::isa<::llvm::ConstantInt>(raw_address))
    {
        auto const mask{shadow.address_mask()};
        if(protection == llvm_jit_memory_protection::guarded_base && fits_guard_tail && partial_limit != 0u && partial_limit - 1u <= mask)
        { raw_prefix = partial_limit; }
        else if(false && is_store && !shadow.shared() && protection == llvm_jit_memory_protection::masked_length)
        {
            auto const minimum{info.declared_minimum_byte_length};
            if(static_offset <= minimum && access_size <= minimum - static_offset && minimum - 1u <= mask &&
               !llvm_jit_memory_span_within_declared_minimum(info, address, static_offset, access_size))
            {
                // A common base predicate covers adjacent small fields. The
                // tail of the minimum and grown pages still use live length.
                constexpr ::std::uint64_t small_fields{64u};
                auto const span{static_offset + access_size};
                raw_prefix = minimum - (span <= small_fields && small_fields <= minimum ? small_fields : span) + 1u;
            }
        }
    }
#endif
    ::std::uint64_t committed_base_limit{};
    // Private memories now use a plain TBAA-separated length load that LLVM
    // LICM hoists out of inner loops directly; splitting a committed-minimum
    // branch around it would prevent LICM hoisting and penalize grown heaps.
    if(false && allow_fault_guard && shadow.enabled() && !shadow.shared() && shadow.stable_address() &&
       protection == llvm_jit_memory_protection::masked_length && access_size <= 16u)
    {
        auto const minimum{info.declared_minimum_byte_length};
        if(static_offset < minimum && access_size <= minimum - static_offset)
        {
            auto const end{static_offset + access_size};
            constexpr ::std::uint64_t fields{64u};
            committed_base_limit = minimum - (end <= fields && fields <= minimum ? fields : end) + 1u;
        }
    }
    if(scalar && address && threaded_host_emission_scope::selected() && protection==llvm_jit_memory_protection::software &&
       !shadow.enabled() && !shadow.ignored_bits() && info.effective_page_limits && info.stable_memory_length_p &&
       ::uwvm2::runtime::wasm_threads::is_shared(*info.memory_p))
    {
        // The child's factory verified that even an imported Wasm alias ends
        // at this world's native definition. Its minimum and page size belong
        // to that definition. A provider or a rebinding cache has no witness.
        auto const shift=info.custom_page_size_log2;
        auto const pages=static_cast<::std::uint_least64_t>(info.effective_page_limits->min);
        if(shift<::std::numeric_limits<::std::size_t>::digits && pages<=(info.stable_memory_reserved_span_bytes>>shift))
        {
            auto const minimum=static_cast<::std::size_t>(pages)<<shift;
            bool fits_address_width{true};
            if constexpr(::std::numeric_limits<::std::size_t>::digits>32)
                fits_address_width=address->getType()->isIntegerTy(64u) || (pages<<shift)<=UINT64_C(0x100000000);
            if(static_offset<minimum && access_size<=minimum-static_offset &&
               fits_address_width &&
               minimum<=info.stable_memory_length_p->load(::std::memory_order_acquire) &&
               threaded_host_emission_scope::record_scalar_bounds(b.GetInsertBlock()->getModule(),*module))
                committed_base_limit=minimum-static_offset-access_size+1u;
        }
    }
    bool const claimed{shadow.enabled() && shadow.ignored_bits()==16u &&
        within_adjacent_private_claim(b,raw_address,state.current_memory_index,static_offset,access_size)};
    auto pointer{claimed ? b.CreateGEP(b.getInt8Ty(),base,
        b.CreateZExtOrTrunc(b.CreateAdd(address,b.getInt64(static_offset)),b.getIntNTy(sizeof(::std::uintptr_t)*CHAR_BIT))) :
        emit_llvm_jit_adm_raw_prefix(b, base, raw_address, static_offset, raw_prefix, [&] {
        return emit_llvm_jit_memory_address(b, base, address, static_offset, access_size, protection, partial_limit,
            [&]() noexcept { return emit_llvm_jit_memory_length(state, true); }, state.current_memory_index,
            info.declared_minimum_byte_length, committed_base_limit);
    })};
    // A successful private claim issued this exact pointer and published its
    // tag to every granule of the proven span. The straight-line witness
    // excludes callbacks, tag writes, alias stores and control transfers.
    // Preserve the ordinary observer path for asynchronous or logged access.
    bool const fresh_private_tag{claimed && !::uwvm2::extension::memtag::pure_asynchronous_requested() &&
        !::uwvm2::extension::memtag::logging_requested()};
    if(pointer != nullptr && checked && !fresh_private_tag)
    {
        auto const tag_extent{shadow.maximum_memory_bytes() / 16u + (shadow.maximum_memory_bytes() % 16u != 0u)};
        if(tag_extent > SIZE_MAX || !shadow.stable_address() || shadow.tag_data() == nullptr) { return nullptr; }
        bool const eff_nuw{protection == llvm_jit_memory_protection::masked_length &&
            shadow.address_mask() <= UINT64_C(0x0000ffffffffffff) && static_offset <= UINT64_C(0x0000ffffffffffff)};
        auto const effective{b.CreateAdd(b.CreateZExtOrTrunc(address,b.getInt64Ty()),b.getInt64(static_offset),"",eff_nuw)};
        bool const deferred_fault{(::uwvm2::extension::memtag::pure_asynchronous_requested() ||
            (::uwvm2::extension::memtag::asymmetric_requested() && is_store &&
             !::uwvm2::extension::memtag::software_asymmetric_fast_trap())) ||
            ::uwvm2::extension::memtag::logging_requested()};
        ::std::uint8_t comparison_mask{0xffu};
        if(!shadow.hardware_selected() && !is_store &&
           ::uwvm2::extension::memtag::store_only_requested() && !::uwvm2::extension::memtag::logging_requested())
        { comparison_mask=0u; }
#if defined(__linux__) && defined(__aarch64__)
        if(shadow.hardware_selected()) { comparison_mask=0u; }
#endif
        // Hardware compares the tag on the native access. Materializing the
        // software shadow symbol would retain a volatile relocation load.
        if(!claimed && comparison_mask && protection == llvm_jit_memory_protection::full_adm_guard &&
           !llvm_jit_memory_span_within_declared_minimum(info,address,static_offset,access_size))
        {
            // A grow-only committed prefix contains the whole interval iff it
            // contains its final byte. Resolve a data fault before reading the
            // software shadow or reporting a color mismatch.
            auto last{b.CreateGEP(b.getInt8Ty(),pointer,b.getInt64(access_size-1u))};
            auto probe{b.CreateLoad(b.getInt8Ty(),last,"memtag.data.preflight")};
            probe->setAlignment(::llvm::Align{1u});
            probe->setVolatile(true);
            emit_llvm_jit_memory_clobber(b);
        }
        bool emitted{true};
        bool used_outlined_check{};
        auto const tags{comparison_mask ?
            get_llvm_jit_memtag_shadow_pointer(state,*module,shadow,tag_extent) : nullptr};
        if constexpr(sizeof(::std::uintptr_t) >= 8u)
        {
            auto const* local{state.local_func_storage_ptr};
            constexpr ::std::size_t outlined_check_body_limit{128uz << 10u};
            bool const giant_function{local != nullptr && local->code_begin != nullptr && local->code_end != nullptr &&
                static_cast<::std::size_t>(local->code_end - local->code_begin) > outlined_check_body_limit};
            if(giant_function && tags != nullptr && comparison_mask == 0xffu && !shadow.shared() && !deferred_fault &&
               !state.debug_activation_enabled && !state.emit_debug_safe_points &&
               state.checkpoint_plan == nullptr && !threaded_host_emission_scope::selected())
            {
                constexpr ::std::uint64_t granule{16u};
                bool needs_two{access_size > 1u};
                if(needs_two)
                {
                    if(auto* const fixed_off{::llvm::dyn_cast<::llvm::ConstantInt>(effective)})
                    { needs_two = (fixed_off->getZExtValue() & (granule - 1u)) + access_size > granule; }
                    else if(llvm_jit_has_no_phi_dependencies(effective))
                    {
                        auto const known{::llvm::computeKnownBits(effective, b.GetInsertBlock()->getModule()->getDataLayout())};
                        needs_two = (known.getMaxValue().getZExtValue() & (granule - 1u)) + access_size > granule;
                    }
                    else
                    {
                        needs_two = details::llvm_jit_phi_opaque_max_low_granule_offset(effective) + access_size > granule;
                    }
                }
                auto const tstart{shadow.tag_start_bit() ? shadow.tag_start_bit() :
                    (raw_address->getType()->getIntegerBitWidth() - 4u)};
                auto* const llvm_mod{b.GetInsertBlock()->getModule()};
                auto const helper_cc{
#if defined(__x86_64__) || defined(_M_X64)
                    target_arch == ::llvm::Triple::x86_64 || target_arch == ::llvm::Triple::UnknownArch ?
                        ::llvm::CallingConv::PreserveMost : get_llvm_jit_host_calling_conv()
#else
                    target_arch == ::llvm::Triple::x86_64 ?
                        ::llvm::CallingConv::PreserveMost : get_llvm_jit_host_calling_conv()
#endif
                };
                auto get_or_create_outlined = [&](bool two, ::llvm::Function* chk1_peer) noexcept -> ::llvm::Function*
                {
                    auto const h_name_u8{::uwvm2::utils::container::u8concat_uwvm(
                        get_llvm_runtime_module_symbol_prefix(*module), u8"_memory", state.current_memory_index,
                        two ? u8"_priv_mte_chk2_s" : u8"_priv_mte_chk1_s", tstart)};
                    auto const h_name{get_llvm_string_ref(h_name_u8)};
                    if(auto* existing{llvm_mod->getFunction(h_name)}) { return existing; }

                    auto* const i64_ty{b.getInt64Ty()};
                    auto* const ptr_ty{b.getPtrTy()};
                    auto* const fn_ty{two ?
                        ::llvm::FunctionType::get(b.getVoidTy(), {i64_ty, i64_ty, i64_ty, ptr_ty}, false) :
                        ::llvm::FunctionType::get(b.getVoidTy(), {i64_ty, i64_ty, ptr_ty}, false)};

                    // Separate cold PreserveMost trap trampoline so the hot check helper
                    // never calls a C-ABI function directly and never spills 8 caller-saved regs.
                    auto const t_name_u8{::uwvm2::utils::container::u8concat_uwvm(
                        get_llvm_runtime_module_symbol_prefix(*module), u8"_memory", state.current_memory_index,
                        two ? u8"_priv_mte_trap2_s" : u8"_priv_mte_trap1_s", tstart)};
                    auto const t_name{get_llvm_string_ref(t_name_u8)};
                    auto* trap_fn{llvm_mod->getFunction(t_name)};
                    if(trap_fn == nullptr)
                    {
                        trap_fn = ::llvm::Function::Create(fn_ty, ::llvm::GlobalValue::InternalLinkage, t_name, llvm_mod);
                        trap_fn->setCallingConv(helper_cc);
                        trap_fn->addFnAttr(::llvm::Attribute::NoInline);
                        trap_fn->addFnAttr(::llvm::Attribute::Cold);
                        trap_fn->addFnAttr(::llvm::Attribute::NoReturn);
                        trap_fn->addFnAttr(::llvm::Attribute::NoUnwind);
                        auto* const t_entry{::llvm::BasicBlock::Create(b.getContext(), "entry", trap_fn)};
                        ::llvm::IRBuilder<> tb{t_entry};
                        auto const t_native{tb.getIntNTy(sizeof(::std::uintptr_t) * CHAR_BIT)};
                        auto* const t_bridge_ty{::llvm::FunctionType::get(tb.getVoidTy(),
                            {t_native, tb.getInt64Ty(), tb.getInt64Ty(), tb.getInt32Ty(), tb.getInt32Ty()}, false)};
                        auto* const t_bridge{get_llvm_runtime_bridge_function_symbol_value<
                            ::uwvm2::runtime::lib::llvm_jit_memtag_trap>(tb, t_bridge_ty)};
                        if(t_bridge == nullptr)
                        {
                            trap_fn->eraseFromParent();
                            return nullptr;
                        }
                        auto* const t_raw{trap_fn->getArg(0u)};
                        auto* const t_eff{trap_fn->getArg(1u)};
                        auto* const t_tags{trap_fn->getArg(two ? 3u : 2u)};
                        auto* const t_tag_byte{tb.CreateTrunc(tb.CreateLShr(t_raw, tstart), tb.getInt8Ty())};
                        auto* const t_tag{tstart + 4u == 64u ?
                            static_cast<::llvm::Value*>(t_tag_byte) :
                            tb.CreateAnd(t_tag_byte, tb.getInt8(15u))};
                        auto* const t_tbaa{get_llvm_jit_tbaa_access_tag(tb.getContext(), "uwvm.tbaa.memtag_shadow")};
                        auto* const t_g0{tb.CreateLShr(t_eff, 4u)};
                        auto* const t_l0{tb.CreateAlignedLoad(tb.getInt8Ty(), tb.CreateGEP(tb.getInt8Ty(), t_tags, t_g0), ::llvm::Align{1u})};
                        t_l0->setMetadata(::llvm::LLVMContext::MD_tbaa, t_tbaa);
                        ::llvm::Value* t_fg{t_g0};
                        ::llvm::Value* t_rep{t_l0};
                        if(two)
                        {
                            auto* const t_g1{tb.CreateLShr(tb.CreateAdd(t_eff, trap_fn->getArg(2u)), 4u)};
                            auto* const t_l1{tb.CreateAlignedLoad(tb.getInt8Ty(), tb.CreateGEP(tb.getInt8Ty(), t_tags, t_g1), ::llvm::Align{1u})};
                            t_l1->setMetadata(::llvm::LLVMContext::MD_tbaa, t_tbaa);
                            auto* const t_first_bad{tb.CreateICmpNE(t_l0, t_tag)};
                            t_fg = tb.CreateSelect(t_first_bad, t_g0, t_g1);
                            t_rep = tb.CreateSelect(t_first_bad, t_l0, t_l1);
                        }
                        auto* const t_mem_id{::llvm::ConstantInt::get(t_native, info.memory_p->diagnostic_owner_memory_index)};
                        auto* const t_call{tb.CreateCall(t_bridge_ty, t_bridge, {
                            t_mem_id, t_raw, tb.CreateShl(t_fg, 4u),
                            tb.CreateZExt(t_tag, tb.getInt32Ty()), tb.CreateZExt(t_rep, tb.getInt32Ty())})};
                        t_call->setTailCallKind(::llvm::CallInst::TCK_NoTail);
                        t_call->addFnAttr(::llvm::Attribute::Cold);
                        t_call->addFnAttr(::llvm::Attribute::NoReturn);
                        apply_llvm_jit_host_calling_conv(t_call);
                        emit_llvm_jit_memory_clobber(tb);
                        tb.CreateUnreachable();
                    }

                    auto* const h{::llvm::Function::Create(fn_ty, ::llvm::GlobalValue::InternalLinkage, h_name, llvm_mod)};
                    h->setCallingConv(helper_cc);
                    h->addFnAttr(::llvm::Attribute::NoInline);
                    h->addFnAttr(::llvm::Attribute::NoUnwind);
                    // Read-only without WillReturn: unlocks GVN/CSE/LICM/DSE in caller
                    // while preventing LLVM from ever removing a trapping tag check.
                    h->setOnlyReadsMemory();
                    h->addFnAttr(two ? "uwvm.memtag.outlined_chk2" : "uwvm.memtag.outlined_chk1");
                    h->addFnAttr("uwvm.memtag.outlined_tstart",
                        tstart == 60u ? "60" : (tstart == 56u ? "56" : (tstart == 28u ? "28" : "0")));
                    if(two && chk1_peer != nullptr)
                    {
                        h->addFnAttr("uwvm.memtag.outlined_chk1_name", chk1_peer->getName());
                    }
                    auto* const h_entry{::llvm::BasicBlock::Create(b.getContext(), "entry", h)};
                    auto* const h_trap{::llvm::BasicBlock::Create(b.getContext(), "trap", h)};
                    auto* const h_ok{::llvm::BasicBlock::Create(b.getContext(), "ok", h)};
                    ::llvm::IRBuilder<> hb{h_entry};
                    auto* const h_raw{h->getArg(0u)};
                    auto* const h_eff{h->getArg(1u)};
                    auto* const h_tags{h->getArg(two ? 3u : 2u)};
                    auto* const h_shifted{hb.CreateLShr(h_raw, tstart)};
                    auto* const h_tag_byte{hb.CreateTrunc(h_shifted, hb.getInt8Ty())};
                    auto* const h_tag{tstart + 4u == 64u ?
                        static_cast<::llvm::Value*>(h_tag_byte) :
                        hb.CreateAnd(h_tag_byte, hb.getInt8(15u))};
                    auto* const h_shadow_tbaa{get_llvm_jit_tbaa_access_tag(hb.getContext(), "uwvm.tbaa.memtag_shadow")};
                    auto* const h_g0{hb.CreateLShr(h_eff, 4u)};
                    auto* const h_c0{hb.CreateGEP(hb.getInt8Ty(), h_tags, h_g0)};
                    auto* const h_t0{hb.CreateAlignedLoad(hb.getInt8Ty(), h_c0, ::llvm::Align{1u})};
                    h_t0->setMetadata(::llvm::LLVMContext::MD_tbaa, h_shadow_tbaa);
                    auto* const likely_w{::llvm::MDBuilder{hb.getContext()}.createBranchWeights(1u, 2000u)};
                    if(two)
                    {
                        // Sequential two-branch check keeps live scratch regs <= 2 (%rax, %r11)
                        // under x86-64 PreserveMost so chk2 never pushes/pops callee-saved regs.
                        auto* const h_chk2{::llvm::BasicBlock::Create(b.getContext(), "chk2", h)};
                        hb.CreateCondBr(hb.CreateICmpNE(h_tag, h_t0), h_trap, h_chk2, likely_w);
                        hb.SetInsertPoint(h_chk2);
                        auto* const h_g1{hb.CreateLShr(hb.CreateAdd(h_eff, h->getArg(2u)), 4u)};
                        auto* const h_c1{hb.CreateGEP(hb.getInt8Ty(), h_tags, h_g1)};
                        auto* const h_t1{hb.CreateAlignedLoad(hb.getInt8Ty(), h_c1, ::llvm::Align{1u})};
                        h_t1->setMetadata(::llvm::LLVMContext::MD_tbaa, h_shadow_tbaa);
                        hb.CreateCondBr(hb.CreateICmpNE(h_tag, h_t1), h_trap, h_ok, likely_w);
                    }
                    else
                    {
                        hb.CreateCondBr(hb.CreateICmpNE(h_tag, h_t0), h_trap, h_ok, likely_w);
                    }
                    hb.SetInsertPoint(h_trap);
                    auto* const h_tcall{two ?
                        hb.CreateCall(trap_fn, {h_raw, h_eff, h->getArg(2u), h_tags}) :
                        hb.CreateCall(trap_fn, {h_raw, h_eff, h_tags})};
                    h_tcall->setCallingConv(helper_cc);
                    h_tcall->setTailCallKind(::llvm::CallInst::TCK_Tail);
                    h_tcall->addFnAttr(::llvm::Attribute::Cold);
                    h_tcall->addFnAttr(::llvm::Attribute::NoReturn);
                    hb.CreateUnreachable();
                    hb.SetInsertPoint(h_ok);
                    hb.CreateRetVoid();
                    return h;
                };
                auto* const chk1_helper{get_or_create_outlined(false, nullptr)};
                auto* const helper{needs_two ? get_or_create_outlined(true, chk1_helper) : chk1_helper};
                if(helper != nullptr)
                {
                    llvm_mod->getOrInsertNamedMetadata("uwvm.memtag.extract");
                    auto* const raw64{b.CreateZExtOrTrunc(raw_address, b.getInt64Ty())};
                    auto* const chk_call{needs_two ?
                        b.CreateCall(helper, {raw64, effective, b.getInt64(access_size - 1u), tags}) :
                        b.CreateCall(helper, {raw64, effective, tags})};
                    chk_call->setCallingConv(helper_cc);
                    used_outlined_check = true;
                }
            }
        }
        if(comparison_mask && !used_outlined_check && (!emit_memtag_scalar_check(b,tags,raw_address,effective,access_size,shadow.shared(),
            [&](::llvm::Value* raw, ::llvm::Value* granule, ::llvm::Value* pointer_tag, ::llvm::Value* stored_tag) noexcept
            {
                auto const native{b.getIntNTy(sizeof(::std::uintptr_t)*CHAR_BIT)};
                auto const type{deferred_fault ? ::llvm::FunctionType::get(b.getVoidTy(),
                    {native,b.getInt64Ty(),b.getInt64Ty(),b.getInt32Ty(),b.getInt32Ty(),b.getInt64Ty(),b.getInt64Ty(),b.getInt64Ty()},false) :
                    ::llvm::FunctionType::get(b.getVoidTy(),{native,b.getInt64Ty(),b.getInt64Ty(),b.getInt32Ty(),b.getInt32Ty()},false)};
                auto const bridge{deferred_fault ? get_llvm_runtime_bridge_function_symbol_value<
                    ::uwvm2::runtime::memtag::deferred::record_llvm_at>(b,type) : get_llvm_runtime_bridge_function_symbol_value<
                    ::uwvm2::runtime::lib::llvm_jit_memtag_trap>(b,type)};
                if(bridge == nullptr) { emitted = false; b.CreateUnreachable(); return; }
                auto const memory_id{::llvm::ConstantInt::get(native,info.memory_p->diagnostic_owner_memory_index)};
                auto const& local{*state.local_func_storage_ptr};
                auto const call{deferred_fault ? b.CreateCall(type,bridge,{memory_id,raw,granule,pointer_tag,stored_tag,
                    b.getInt64(local.module_id),b.getInt64(local.function_index),b.getInt64(state.current_wasm_op_offset)}) :
                    b.CreateCall(type,bridge,{memory_id,raw,granule,pointer_tag,stored_tag})};
                call->setTailCallKind(::llvm::CallInst::TCK_NoTail);
                // This five-argument Guest trap uses the same final managed
                // Invoke/cleanup qualification as integer and bounds traps.
                if(!deferred_fault)
                {
                    call->addFnAttr(::llvm::Attribute::Cold);
                    call->addFnAttr(::llvm::Attribute::NoReturn);
                    call->setMetadata("uwvm.managed.trap.candidate", ::llvm::MDNode::get(b.getContext(), {}));
                }
                apply_llvm_jit_host_calling_conv(call);
                emit_llvm_jit_memory_clobber(b);
                if(!deferred_fault) { b.CreateUnreachable(); }
            }, base, !state.emit_debug_safe_points && !threaded_host_emission_scope::selected()
                ? info.declared_minimum_byte_length : 0u,deferred_fault,comparison_mask,shadow.tag_start_bit(),
                shadow.has_private_tag_lookahead()) || !emitted)) { return nullptr; }
        if((deferred_fault || (!is_store && ::uwvm2::extension::memtag::pure_asynchronous_requested())) &&
           state.memtag_direct_origin_offset==state.current_wasm_op_offset)
        {
            // This direct private access never acquires an owner lock or calls
            // host code. It keeps every bounds/tag proof and records precise
            // source constants on failure. Control/host/atomic/GC boundaries
            // still drain queued evidence; fallback helpers keep their origin.
            for(auto& handle:state.memtag_direct_origin_calls)
            { if(auto* call=::llvm::dyn_cast_or_null<::llvm::CallInst>(handle)) { call->eraseFromParent(); } }
            state.memtag_direct_origin_calls.clear();
        }
    }
#if defined(__linux__) && defined(__aarch64__)
    if(pointer != nullptr && checked && shadow.hardware_selected() &&
       (is_store || !::uwvm2::extension::memtag::store_only_requested() || ::uwvm2::extension::memtag::logging_requested()))
    {
        // This witness comes from the real native mmap reservation. MTE
        // activation/restore/growth recheck the canonical-span contract;
        // a cache load in another process cannot weaken that admission.
        bool const canonical{::uwvm2::extension::memtag::hardware_mte::canonical_native_span(
            reinterpret_cast<::std::uintptr_t>(info.stable_memory_begin),
            info.stable_memory_reserved_span_bytes)};
        constexpr auto host_tag_start{::uwvm2::extension::memtag::arm_mte_layout.host_start};
        constexpr auto native_address_mask{(UINT64_C(1) << host_tag_start) - 1u};
        auto const guest_mask{shadow.address_mask()};
        if(canonical && raw_address->getType()->isIntegerTy(64u) &&
           shadow.tag_start_bit()==host_tag_start && guest_mask<=native_address_mask)
        {
            // The ordinary bounds path has already checked the address.
            // The full native reservation fits below the hardware tag,
            // so adding its base and the displacement cannot alter it.
            // Preserve exactly four tag bits while clearing other ADM bits.
            auto const tagged_offset{b.CreateAnd(raw_address,guest_mask | (UINT64_C(15) << host_tag_start))};
            pointer=b.CreateGEP(b.getInt8Ty(),base,b.CreateAdd(tagged_offset,b.getInt64(static_offset)),"memory.hardware.tagged");
        }
        else { pointer=emit_memtag_hardware_pointer(b,base,raw_address,pointer,shadow.tag_start_bit(),canonical); }
        if(pointer==nullptr) { return nullptr; }
    }
#endif
    if(pointer != nullptr && is_store && !claimed && protection != llvm_jit_memory_protection::software &&
       protection != llvm_jit_memory_protection::masked_length &&
       !(x86_64_atomic_page_fault && access_size <= 8uz) &&
       !(protection == llvm_jit_memory_protection::full_adm_guard && checked && !shadow.hardware_selected()))
    {
        auto effective{b.CreateAdd(b.CreateZExtOrTrunc(address, b.getInt64Ty()), b.getInt64(static_offset))};
        // Proven in-bounds stores need no last-byte probe. The actual store
        // remains volatile, preserving guest state before a later trap/callback.
        if(!llvm_jit_memory_span_within_declared_minimum(info, address, static_offset, access_size))
        { emit_llvm_jit_guarded_store_preflight(b, pointer, effective, access_size, info.custom_page_size_log2); }
    }
    if(pointer != nullptr && !info.direct_memory_is_shared && !shadow.shared() && !shadow.hardware_selected() &&
       (claimed || protection == llvm_jit_memory_protection::software || protection == llvm_jit_memory_protection::masked_length) &&
       !state.emit_debug_safe_points && state.checkpoint_plan == nullptr && !threaded_host_emission_scope::selected())
    {
        // Software bounds (and any software MTE tag check) already proved this
        // private span cannot fault in a guard page or hardware MTE check.
        // Non-volatile linear-data IR with distinct TBAA lets LLVM GVN/LICM
        // deduplicate repeated tag and length checks across guest accesses.
        state.last_direct_pointer_software_bounded = true;
    }
    return pointer;
}

enum class llvm_jit_shared_memtag_effect : unsigned char { data_access, load_tag, atomic_access };

// Expand one scalar/SIMD effect or a tag read on a stable shared owner. The bridge
// remains the authority for contention, faults, and unsupported mappings.
// Success holds the owner's fair reader count across the complete effect.
[[nodiscard]] UWVM_NOINLINE inline ::llvm::Value* emit_llvm_jit_shared_memtag_access(
    runtime_local_func_llvm_jit_emit_state_t& state, ::llvm::CallInst* bridge,
    ::llvm::Value* raw, ::std::uint64_t displacement, ::std::size_t bytes,
    ::llvm::function_ref<::llvm::Value*(::llvm::Value*)> emit_effect,
    llvm_jit_shared_memtag_effect effect_kind = llvm_jit_shared_memtag_effect::data_access,
    bool is_store = true) noexcept
{
#if (defined(__linux__) || defined(__APPLE__)) && (defined(__x86_64__) || defined(__aarch64__)) && !LLVM_THREAD_SANITIZER_BUILD
    namespace locks = ::uwvm2::utils::mutex;
    namespace mt = ::uwvm2::extension::memtag;
    if(!bridge || !raw || !state.selected_memory_access_info_resolved ||
       state.emit_debug_safe_points || threaded_host_emission_scope::selected() ||
       mt::logging_requested() || mt::deferred_asynchronous_requested() || mt::hardware_checked_access_requested())
    { return bridge; }
    if(use_out_of_line_memtag_access(state)) { return bridge; }

    auto const& info{state.selected_memory_access_info};
    if(!info.memory_p || !info.stable_memory_begin || !info.stable_memory_length_p || !info.stable_memory_reserved_span_bytes)
    { return bridge; }
    auto const& shadow{info.memory_p->memtag_shadow};
    bool const load_tag{effect_kind == llvm_jit_shared_memtag_effect::load_tag};
    bool const compare_tags{state.current_memory_executes_memtag() && !load_tag &&
        (is_store || !mt::store_only_requested() || mt::logging_requested())};
    auto const gate_word{shadow.shared_tag_lease_word()};
    auto const mask{shadow.address_mask()};
    if(!shadow.enabled() || !shadow.shared() || !shadow.stable_address() || !gate_word ||
       !shadow.ignored_bits() || !bytes || bytes>16u || (!load_tag && !emit_effect) ||
       !raw->getType()->isIntegerTy(static_cast<unsigned>(shadow.width())) ||
       !::uwvm2::extension::adm::masked_access_fits(mask,displacement,bytes,UINT64_MAX))
    { return bridge; }

    auto& b{*state.ir_builder};
    auto* const origin{bridge->getParent()};
    if(b.GetInsertBlock()!=origin || bridge->getNextNode() || !bridge->use_empty() ||
       origin->getModule()->getDataLayout().getPointerSizeInBits()!=64u ||
       !origin->getModule()->getDataLayout().isLittleEndian())
    { return bridge; }

    auto const& module{*state.local_func_storage_ptr->runtime_module_ptr};
    auto const prefix{::uwvm2::utils::container::u8concat_uwvm(get_llvm_runtime_module_symbol_prefix(module),
        u8"_memory",state.current_memory_index)};
    auto symbol = [&](::std::uintptr_t address, ::std::size_t extent, auto const& suffix) noexcept
    {
        auto const name{::uwvm2::utils::container::u8concat_uwvm(prefix,suffix)};
        return get_llvm_external_host_byte_span_pointer(b,address,extent,
            ::uwvm2::utils::container::u8string_view{name.data(),name.size()});
    };
    b.SetInsertPoint(bridge);
    auto const gate_name{::uwvm2::utils::container::u8concat_uwvm(prefix,u8"_memtag_gate")};
    auto* const gate{get_llvm_external_host_byte_span_pointer(b,
        reinterpret_cast<::std::uintptr_t>(gate_word),sizeof(*gate_word),
        ::uwvm2::utils::container::u8string_view{gate_name.data(),gate_name.size()})};
    auto* const base{load_tag ? nullptr : symbol(reinterpret_cast<::std::uintptr_t>(info.stable_memory_begin),
        info.stable_memory_reserved_span_bytes,u8"_begin")};
    auto const length_name{::uwvm2::utils::container::u8concat_uwvm(prefix,u8"_length")};
    auto* const length_ptr{get_llvm_external_host_object_pointer(b,
        reinterpret_cast<::std::uintptr_t>(info.stable_memory_length_p),b.getInt64Ty(),
        ::uwvm2::utils::container::u8string_view{length_name.data(),length_name.size()})};
    auto const tag_extent{shadow.maximum_memory_bytes()/16u + (shadow.maximum_memory_bytes()%16u != 0u)};
    auto* const tags{load_tag || compare_tags ? get_llvm_jit_memtag_shadow_pointer(state,module,shadow,tag_extent) : nullptr};
    b.SetInsertPoint(origin);
    if(!gate || !length_ptr || (!load_tag && !base) || ((load_tag || compare_tags) && !tags)) { return bridge; }

    // A retained lease has a single stable owner. A multi-memory function
    // takes a bounded one-operation lease, avoiding nested owner acquisition.
    ::llvm::AllocaInst* reader{};
    ::llvm::Function* acquire_helper{};
    ::llvm::Function* release_helper{};
    if(module.imported_memory_vec_storage.size() + module.local_defined_memory_vec_storage.size() == 1u &&
       state.checkpoint_plan == nullptr && state.pending_numeric_plan == nullptr && state.debug_native_provenance == nullptr)
    {
        auto* const llvm_mod{origin->getModule()};
        auto const acq_name_u8{::uwvm2::utils::container::u8concat_uwvm(prefix,u8"_shared_memtag_acquire")};
        auto const rel_name_u8{::uwvm2::utils::container::u8concat_uwvm(prefix,u8"_shared_memtag_release")};
        auto const acq_name{get_llvm_string_ref(acq_name_u8)};
        auto const rel_name{get_llvm_string_ref(rel_name_u8)};
        auto const gate_align{::llvm::Align{alignof(::std::atomic_uint)}};
        auto const reader_inc{locks::rwlock_reader_mask()};
        acquire_helper = llvm_mod->getFunction(acq_name);
        if(acquire_helper == nullptr)
        {
            auto* const fn_ty{::llvm::FunctionType::get(b.getInt64Ty(),{b.getInt64Ty(),b.getInt64Ty()},false)};
            acquire_helper = ::llvm::Function::Create(fn_ty,::llvm::GlobalValue::InternalLinkage,acq_name,llvm_mod);
            acquire_helper->setCallingConv(::llvm::CallingConv::PreserveMost);
            acquire_helper->addFnAttr(::llvm::Attribute::NoInline);
            acquire_helper->addFnAttr(::llvm::Attribute::NoUnwind);
            acquire_helper->addFnAttr(::llvm::Attribute::Cold);
            acquire_helper->addFnAttr("uwvm.memtag.shared_acquire");
            auto* const h_entry{::llvm::BasicBlock::Create(b.getContext(),"entry",acquire_helper)};
            auto* const h_rel{::llvm::BasicBlock::Create(b.getContext(),"release_old",acquire_helper)};
            auto* const h_admit{::llvm::BasicBlock::Create(b.getContext(),"admit",acquire_helper)};
            auto* const h_claim{::llvm::BasicBlock::Create(b.getContext(),"claim",acquire_helper)};
            auto* const h_fail{::llvm::BasicBlock::Create(b.getContext(),"fail",acquire_helper)};
            ::llvm::IRBuilder<> hb{h_entry};
            auto* const h_gate{get_llvm_external_host_byte_span_pointer(hb,
                reinterpret_cast<::std::uintptr_t>(gate_word),sizeof(*gate_word),
                ::uwvm2::utils::container::u8string_view{gate_name.data(),gate_name.size()})};
            auto* const h_length_ptr{get_llvm_external_host_object_pointer(hb,
                reinterpret_cast<::std::uintptr_t>(info.stable_memory_length_p),b.getInt64Ty(),
                ::uwvm2::utils::container::u8string_view{length_name.data(),length_name.size()})};
            hb.SetInsertPoint(h_entry);
            auto* const arg_committed{acquire_helper->getArg(0u)};
            auto* const arg_end{acquire_helper->getArg(1u)};
            hb.CreateCondBr(hb.CreateIsNotNull(arg_committed),h_rel,h_admit);
            hb.SetInsertPoint(h_rel);
            hb.CreateAtomicRMW(::llvm::AtomicRMWInst::Sub,h_gate,hb.getInt32(reader_inc),gate_align,::llvm::AtomicOrdering::Release);
            hb.CreateRet(hb.getInt64(0u));
            hb.SetInsertPoint(h_admit);
            auto* const live_len{hb.CreateAlignedLoad(hb.getInt64Ty(),h_length_ptr,::llvm::Align{alignof(::std::uintptr_t)})};
            live_len->setAtomic(::llvm::AtomicOrdering::Acquire);
            auto* const fits{hb.CreateICmpULE(arg_end,live_len)};
            auto* const old{load_llvm_jit_shared_memtag_gate(hb,h_gate)};
            auto const wmask{locks::rwlock_writer_mask()|locks::rwlock_pending_mask()};
            auto* const avail{hb.CreateIsNull(hb.CreateAnd(old,wmask))};
            auto* const room{hb.CreateICmpULE(old,hb.getInt32(UINT_MAX-reader_inc))};
            hb.CreateCondBr(hb.CreateAnd(fits,hb.CreateAnd(avail,room)),h_claim,h_fail);
            hb.SetInsertPoint(h_claim);
            auto* const xchg{hb.CreateAtomicCmpXchg(h_gate,old,hb.CreateAdd(old,hb.getInt32(reader_inc)),gate_align,
                ::llvm::AtomicOrdering::Acquire,::llvm::AtomicOrdering::Monotonic)};
            hb.CreateRet(hb.CreateSelect(hb.CreateExtractValue(xchg,1u),live_len,hb.getInt64(0u)));
            hb.SetInsertPoint(h_fail);
            hb.CreateRet(hb.getInt64(0u));
        }
        release_helper = llvm_mod->getFunction(rel_name);
        if(release_helper == nullptr)
        {
            auto* const fn_ty{::llvm::FunctionType::get(b.getVoidTy(),false)};
            release_helper = ::llvm::Function::Create(fn_ty,::llvm::GlobalValue::InternalLinkage,rel_name,llvm_mod);
            release_helper->setCallingConv(::llvm::CallingConv::PreserveMost);
            release_helper->addFnAttr(::llvm::Attribute::NoInline);
            release_helper->addFnAttr(::llvm::Attribute::NoUnwind);
            release_helper->addFnAttr(::llvm::Attribute::Cold);
            release_helper->addFnAttr("uwvm.memtag.shared_release");
            auto* const h_entry{::llvm::BasicBlock::Create(b.getContext(),"entry",release_helper)};
            ::llvm::IRBuilder<> hb{h_entry};
            auto* const r_gate{get_llvm_external_host_byte_span_pointer(hb,
                reinterpret_cast<::std::uintptr_t>(gate_word),sizeof(*gate_word),
                ::uwvm2::utils::container::u8string_view{gate_name.data(),gate_name.size()})};
            hb.SetInsertPoint(h_entry);
            hb.CreateAtomicRMW(::llvm::AtomicRMWInst::Sub,r_gate,hb.getInt32(reader_inc),gate_align,::llvm::AtomicOrdering::Release);
            hb.CreateRetVoid();
        }
        if(state.shared_memtag_reader_length == nullptr)
        {
            auto& entry{origin->getParent()->getEntryBlock()};
            ::llvm::IRBuilder<> prologue{&entry,entry.getFirstInsertionPt()};
            state.shared_memtag_reader_length = prologue.CreateAlloca(b.getInt64Ty(),nullptr,"memtag.reader.length");
            state.shared_memtag_reader_length->setMetadata("uwvm.memtag.reader", ::llvm::MDNode::get(b.getContext(), {}));
            prologue.CreateStore(::llvm::Constant::getNullValue(b.getInt64Ty()),state.shared_memtag_reader_length);
            state.shared_memtag_gate = gate;
            state.shared_memtag_release_helper = release_helper;
        }
        if(state.shared_memtag_gate == gate) { reader = state.shared_memtag_reader_length; }
    }

    auto block = [&](char const* name) noexcept
    { return ::llvm::BasicBlock::Create(b.getContext(),name,origin->getParent()); };
    auto* const effect{block("memtag.shared.effect")};
    auto* const slow{block("memtag.shared.bridge")};
    auto* const done{block("memtag.shared.done")};
    auto* const acquired{compare_tags ? block("memtag.shared.check") : effect};
    auto* const miss{compare_tags && !reader ? block("memtag.shared.release") : slow};
    auto* const likely{::llvm::MDBuilder{b.getContext()}.createBranchWeights(2000u,1u)};
    auto* const proof{reader ? ::llvm::MDNode::get(b.getContext(),{}) : nullptr};
    auto const gate_alignment{::llvm::Align{alignof(::std::atomic_uint)}};
    auto const reader_increment{locks::rwlock_reader_mask()};
    auto* const readers{b.getInt32(reader_increment)};
    auto release = [&]() noexcept
    { b.CreateAtomicRMW(::llvm::AtomicRMWInst::Sub,gate,readers,gate_alignment,::llvm::AtomicOrdering::Release); };
    auto mark = [&](::llvm::Instruction* instruction) noexcept
    { if(proof) { instruction->setMetadata(shared_memtag_access_metadata,proof); } };

    bridge->removeFromParent();
    bridge->addFnAttr(::llvm::Attribute::Cold);
    if(reader)
    {
        bridge->setMetadata("uwvm.memtag.cold_bridge", ::llvm::MDNode::get(b.getContext(), {}));
    }
    b.SetInsertPoint(slow);
    b.Insert(bridge);
    b.CreateBr(done);

    b.SetInsertPoint(origin);
    bool const no_end_overflow{bytes != 0u && bytes <= 64u &&
        mask <= UINT64_C(0x0000ffffffffffff) && displacement <= UINT64_C(0x0000ffffffffffff)};
    auto* const offset{b.CreateAdd(b.CreateAnd(b.CreateZExtOrTrunc(raw,b.getInt64Ty()),b.getInt64(mask)),
        b.getInt64(displacement), "", no_end_overflow)};
    auto* const end{b.CreateAdd(offset,b.getInt64(bytes), "", no_end_overflow)};
    if(reader)
    {
        auto* const try_acquire{block("memtag.shared.try_acquire")};
        auto* const acquire_ok{block("memtag.shared.acquired")};
        auto* const acquire_fail{block("memtag.shared.acquire_fail")};
        // A successful lease covers a nonempty span, so its acquired length is
        // nonzero. One comparison proves both the active lease and bounds.
        // Outlining cold acquire/release into PreserveMost helpers keeps hot
        // loops small and preserves live base/shadow registers across checks.
        auto* const committed{b.CreateLoad(b.getInt64Ty(),reader)};
        b.CreateCondBr(b.CreateICmpULE(end,committed),acquired,try_acquire,likely);
        b.SetInsertPoint(try_acquire);
        auto* const new_len{b.CreateCall(acquire_helper,{committed,end})};
        new_len->setCallingConv(acquire_helper->getCallingConv());
        new_len->addFnAttr(::llvm::Attribute::Cold);
        mark(new_len);
        mark(b.CreateCondBr(b.CreateIsNotNull(new_len),acquire_ok,acquire_fail,likely));
        b.SetInsertPoint(acquire_ok);
        b.CreateStore(new_len,reader);
        mark(b.CreateBr(acquired));
        b.SetInsertPoint(acquire_fail);
        b.CreateStore(b.getInt64(0u),reader);
        b.CreateBr(slow);
    }
    else
    {
        auto* const admission{block("memtag.shared.admit")};
        auto* const claim{block("memtag.shared.claim")};
        b.CreateBr(admission);
        b.SetInsertPoint(admission);
        auto* const length{b.CreateAlignedLoad(b.getInt64Ty(),length_ptr,::llvm::Align{alignof(::std::uintptr_t)})};
        length->setAtomic(::llvm::AtomicOrdering::Acquire);
        auto* const fits{b.CreateICmpULE(end,length)};
        auto* const old{load_llvm_jit_shared_memtag_gate(b,gate)};
        auto const writer_mask{locks::rwlock_writer_mask()|locks::rwlock_pending_mask()};
        auto* const available{b.CreateIsNull(b.CreateAnd(old,writer_mask))};
        auto* const room{b.CreateICmpULE(old,b.getInt32(UINT_MAX-reader_increment))};
        mark(b.CreateCondBr(b.CreateAnd(fits,b.CreateAnd(available,room)),claim,slow,likely));
        b.SetInsertPoint(claim);
        auto* const exchanged{b.CreateAtomicCmpXchg(gate,old,b.CreateAdd(old,readers),gate_alignment,
            ::llvm::AtomicOrdering::Acquire,::llvm::AtomicOrdering::Monotonic)};
        mark(b.CreateCondBr(b.CreateExtractValue(exchanged,1u),acquired,slow,likely));
    }

    auto* const shadow_tbaa{reader ? get_llvm_jit_tbaa_access_tag(b.getContext(), "uwvm.tbaa.memtag_shadow") : nullptr};
    auto stored_tag = [&](::llvm::Value* at) noexcept
    {
        static_assert(sizeof(::std::atomic<::std::uint8_t>)==1u);
        auto* const cell{b.CreateGEP(b.getInt8Ty(),tags,b.CreateLShr(at,4u))};
        auto* const tag{b.CreateAlignedLoad(b.getInt8Ty(),cell,::llvm::Align{1u})};
        if(!reader) { tag->setAtomic(::llvm::AtomicOrdering::Monotonic); }
        else { tag->setMetadata(::llvm::LLVMContext::MD_tbaa,shadow_tbaa); }
        return tag;
    };
    b.SetInsertPoint(acquired);
    if(compare_tags)
    {
        auto* const shifted_raw{b.CreateLShr(raw,shadow.tag_start_bit())};
        if(auto* shift{::llvm::dyn_cast<::llvm::BinaryOperator>(shifted_raw)})
        {
            b.GetInsertBlock()->getModule()->getOrInsertNamedMetadata("uwvm.memtag.extract");
            shift->setMetadata("uwvm.memtag.extract", ::llvm::MDNode::get(b.getContext(), {}));
        }
        auto* const expected_byte{b.CreateTrunc(shifted_raw,b.getInt8Ty())};
        auto* const expected{shadow.tag_start_bit() + 4u == raw->getType()->getIntegerBitWidth() ?
            static_cast<::llvm::Value*>(expected_byte) :
            b.CreateAnd(expected_byte,b.getInt8(15u))};
        constexpr auto granule{::uwvm2::extension::memtag::granule_size};
        // Naturally aligned 1/2/4/8-byte atomics (pre-validated by atomic alignment check)
        // never cross a 16-byte granule boundary, so only the first granule needs checking.
        bool needs_second{bytes > 1u && effect_kind != llvm_jit_shared_memtag_effect::atomic_access};
        if(needs_second)
        {
            if(auto* const fixed_offset{::llvm::dyn_cast<::llvm::ConstantInt>(offset)})
            { needs_second = (fixed_offset->getZExtValue() & (granule - 1u)) + bytes > granule; }
            else if(llvm_jit_has_no_phi_dependencies(offset))
            {
                auto const known{::llvm::computeKnownBits(offset, origin->getModule()->getDataLayout())};
                needs_second = (known.getMaxValue().getZExtValue() & (granule - 1u)) + bytes > granule;
            }
            else
            {
                needs_second = details::llvm_jit_phi_opaque_max_low_granule_offset(offset) + bytes > granule;
            }
        }
        if(reader)
        {
            // Keep each hot shadow check single-use in its own block so x86-64
            // folds load+cmp into one cmpb instruction without stealing extra
            // registers. Reload the failing color inside the cold NoReturn trap
            // block before releasing the reader lease.
            auto* const trap_block{block("memtag.shared.trap")};
            auto* const first_tag{stored_tag(offset)};
            ::llvm::Value* fail_pos{offset};
            if(needs_second)
            {
                auto* const check2{block("memtag.shared.check2")};
                mark(b.CreateCondBr(b.CreateICmpEQ(first_tag, expected), check2, trap_block, likely));
                b.SetInsertPoint(check2);
                auto* const last_pos{b.CreateSub(end, b.getInt64(1u))};
                auto* const last_tag{stored_tag(last_pos)};
                mark(b.CreateCondBr(b.CreateICmpEQ(last_tag, expected), effect, trap_block, likely));
                b.SetInsertPoint(trap_block);
                auto* const fail_phi{b.CreatePHI(b.getInt64Ty(), 2u)};
                fail_phi->addIncoming(offset, acquired);
                fail_phi->addIncoming(last_pos, check2);
                fail_pos = fail_phi;
            }
            else
            {
                mark(b.CreateCondBr(b.CreateICmpEQ(first_tag, expected), effect, trap_block, likely));
                b.SetInsertPoint(trap_block);
            }
            auto* const reported{stored_tag(fail_pos)};
            mark(reported);
            auto* const failing_granule{b.CreateLShr(fail_pos, 4u)};
            auto* const rel_call{b.CreateCall(release_helper)};
            rel_call->setCallingConv(release_helper->getCallingConv());
            rel_call->addFnAttr(::llvm::Attribute::Cold);
            mark(rel_call);
            b.CreateStore(b.getInt64(0u),reader);
            auto const native{b.getIntNTy(sizeof(::std::uintptr_t)*CHAR_BIT)};
            auto* const trap_type{::llvm::FunctionType::get(b.getVoidTy(),
                {native,b.getInt64Ty(),b.getInt64Ty(),b.getInt32Ty(),b.getInt32Ty()},false)};
            auto* const trap_fn{get_llvm_runtime_bridge_function_symbol_value<
                ::uwvm2::runtime::lib::llvm_jit_memtag_trap>(b,trap_type)};
            if(trap_fn == nullptr) { b.CreateUnreachable(); return nullptr; }
            auto* const memory_id{::llvm::ConstantInt::get(native,info.memory_p->diagnostic_owner_memory_index)};
            auto* const trap_call{b.CreateCall(trap_type,trap_fn,{
                memory_id,
                b.CreateZExtOrTrunc(raw,b.getInt64Ty()),
                b.CreateShl(failing_granule,4u),
                b.CreateZExt(expected,b.getInt32Ty()),
                b.CreateZExt(reported,b.getInt32Ty())})};
            trap_call->setTailCallKind(::llvm::CallInst::TCK_NoTail);
            trap_call->addFnAttr(::llvm::Attribute::Cold);
            trap_call->addFnAttr(::llvm::Attribute::NoReturn);
            trap_call->setMetadata("uwvm.managed.trap.candidate", ::llvm::MDNode::get(b.getContext(), {}));
            apply_llvm_jit_host_calling_conv(trap_call);
            emit_llvm_jit_memory_clobber(b);
            b.CreateUnreachable();
        }
        else
        {
            auto* const first_tag{stored_tag(offset)};
            ::llvm::Value* matched{};
            if(needs_second)
            {
                auto* const last_pos{b.CreateSub(end,b.getInt64(1u))};
                auto* const last_tag{stored_tag(last_pos)};
                matched=b.CreateICmpEQ(b.CreateOr(b.CreateXor(first_tag,expected),b.CreateXor(last_tag,expected)),b.getInt8(0u));
            }
            else { matched=b.CreateICmpEQ(first_tag,expected); }
            mark(b.CreateCondBr(matched,effect,miss,likely));
            b.SetInsertPoint(miss);
            release();
            b.CreateBr(slow);
        }
    }

    b.SetInsertPoint(effect);
    ::llvm::Value* value{};
    if(load_tag)
    {
        // This instruction returns the current allocation tag independently
        // of runtime access checking. Keep the other ADM bits of the pointer.
        auto const geometry{shadow.geometry()};
        auto* const color{b.CreateAnd(stored_tag(offset),b.getInt8(15u))};
        auto* const cleared{b.CreateAnd(raw,::llvm::ConstantInt::get(raw->getType(),~geometry.pointer_tag_mask))};
        auto* const tagged{b.CreateOr(cleared,b.CreateShl(b.CreateZExt(color,raw->getType()),geometry.start_bit))};
        value = b.CreateZExtOrTrunc(tagged,bridge->getType());
    }
    else { value = emit_effect(b.CreateGEP(b.getInt8Ty(),base,offset)); }
    if(!value) { return nullptr; }
    auto* const effect_end{b.GetInsertBlock()};
    if(!reader) { release(); }
    mark(b.CreateBr(done));
    b.SetInsertPoint(done);
    if(bridge->getType()->isVoidTy()) { return bridge; }
    auto* const result{b.CreatePHI(bridge->getType(),2u)};
    result->addIncoming(bridge,slow);
    result->addIncoming(value,effect_end);
    return result;
#else
    static_cast<void>(state);
    static_cast<void>(raw);
    static_cast<void>(displacement);
    static_cast<void>(bytes);
    static_cast<void>(emit_effect);
    static_cast<void>(effect_kind);
    static_cast<void>(is_store);
    return bridge;
#endif
}
