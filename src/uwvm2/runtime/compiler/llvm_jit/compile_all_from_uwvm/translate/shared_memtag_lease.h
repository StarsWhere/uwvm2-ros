#if defined(__linux__) && defined(__x86_64__) && !LLVM_THREAD_SANITIZER_BUILD
inline constexpr char shared_memtag_access_metadata[]{"uwvm.memtag.access"};

[[nodiscard]] inline ::llvm::LoadInst* load_llvm_jit_shared_memtag_gate(
    ::llvm::IRBuilder<>& builder, ::llvm::Value* gate) noexcept
{
    static_assert(sizeof(::std::atomic_uint) == sizeof(::std::uint32_t));
    auto* const load{builder.CreateAlignedLoad(builder.getInt32Ty(), gate, ::llvm::Align{alignof(::std::atomic_uint)}, true)};
    load->setAtomic(::llvm::AtomicOrdering::Monotonic);
    return load;
}

[[nodiscard]] inline bool is_llvm_jit_shared_memtag_lease_boundary(::llvm::Instruction const& instruction) noexcept
{
    if(::llvm::isa<::llvm::PHINode, ::llvm::BranchInst, ::llvm::SwitchInst>(instruction) || instruction.isEHPad()) { return false; }
    auto native_local = [](::llvm::Value const* pointer, ::llvm::Type const* type, ::llvm::Align alignment) noexcept
    {
        auto* const slot{::llvm::dyn_cast<::llvm::AllocaInst>(pointer)};
        return slot && slot->isStaticAlloca() && !slot->isArrayAllocation() &&
            slot->getAllocatedType() == type && slot->getAlign() >= alignment;
    };
    if(auto* const load{::llvm::dyn_cast<::llvm::LoadInst>(&instruction)})
    { return !load->isSimple() || !native_local(load->getPointerOperand(), load->getType(), load->getAlign()); }
    if(auto* const store{::llvm::dyn_cast<::llvm::StoreInst>(&instruction)})
    { return !store->isSimple() || !native_local(store->getPointerOperand(), store->getValueOperand()->getType(), store->getAlign()); }
    return ::llvm::isa<::llvm::CallBase>(instruction) || instruction.isTerminator() ||
        instruction.mayReadOrWriteMemory() || !::llvm::isSafeToSpeculativelyExecute(&instruction);
}

// The Wasm translator marks its checked byte effects and the associated
// stable owner reads. Everything else that can call out, fault or exit ends
// the current reader. The slot is private to this native activation.
inline void finish_llvm_jit_shared_memtag_lease(runtime_local_func_llvm_jit_emit_state_t& state) noexcept
{
    namespace locks = ::uwvm2::utils::mutex;
    auto* const reader{state.shared_memtag_reader_length};
    auto* const length_type{reader->getAllocatedType()};
    auto* const gate{state.shared_memtag_gate};
    enum class lease_flow : unsigned char { unchanged, released, acquired };
    struct block_flow
    {
        unsigned order{};
        lease_flow exit{};
        bool incoming{};
    };
    auto const lease_action = [&](::llvm::Instruction const& instruction, bool admitted) noexcept
    {
        if(auto* const store{::llvm::dyn_cast<::llvm::StoreInst>(&instruction)}; store && store->getPointerOperand() == reader)
        {
            auto* const committed{::llvm::dyn_cast<::llvm::ConstantInt>(store->getValueOperand())};
            return committed && committed->isZero() ? lease_flow::released : lease_flow::acquired;
        }
        if(!admitted && !instruction.getMetadata(shared_memtag_access_metadata) &&
           is_llvm_jit_shared_memtag_lease_boundary(instruction))
        { return lease_flow::released; }
        return lease_flow::unchanged;
    };

    ::llvm::ReversePostOrderTraversal<::llvm::Function*> reachable{state.llvm_function};
    ::llvm::DenseMap<::llvm::BasicBlock*, block_flow> flow{};
    ::llvm::SmallVector<::llvm::BasicBlock*, 32u> work{};
    unsigned order{};
    for(auto* block : reachable)
    {
        auto const admitted{block->getTerminator()->getMetadata(shared_memtag_access_metadata) != nullptr};
        auto& facts{flow[block]};
        facts.order = order++;
        for(auto const& instruction : *block)
        {
            auto const action{lease_action(instruction, admitted)};
            if(action != lease_flow::unchanged) { facts.exit = action; }
        }
        if(facts.exit == lease_flow::acquired) { work.push_back(block); }
    }
    // Only transparent blocks need to propagate a newly arriving reader.
    // Each block's entry changes from clear to possibly held at most once.
    while(!work.empty())
    {
        auto* const block{work.pop_back_val()};
        for(auto* successor : ::llvm::successors(block))
        {
            auto& facts{flow.find(successor)->second};
            if(facts.incoming) { continue; }
            facts.incoming = true;
            if(facts.exit == lease_flow::unchanged) { work.push_back(successor); }
        }
    }

    struct release_point { ::llvm::Instruction* instruction{}; bool writer_pending_only{}; };
    ::llvm::SmallVector<release_point, 32u> releases{};
    for(auto* block : reachable)
    {
        auto const facts{flow.find(block)->second};
        auto const admitted{block->getTerminator()->getMetadata(shared_memtag_access_metadata) != nullptr};
        auto held{facts.incoming};
        for(auto& instruction : *block)
        {
            auto const action{lease_action(instruction, admitted)};
            if(instruction.getMetadata(shared_memtag_access_metadata))
            { instruction.setMetadata(shared_memtag_access_metadata, nullptr); }
            if(action == lease_flow::acquired) { held = true; }
            else if(action == lease_flow::released)
            {
                auto* const store{::llvm::dyn_cast<::llvm::StoreInst>(&instruction)};
                if(held && (!store || store->getPointerOperand() != reader)) { releases.push_back({&instruction}); }
                held = false;
            }
        }
        if(!held) { continue; }
        // Every reachable cycle contains a non-increasing RPO edge. This
        // also covers loops that execute no further accesses on this owner.
        for(auto* successor : ::llvm::successors(block))
        {
            if(flow.find(successor)->second.order <= facts.order)
            {
                releases.push_back({block->getTerminator(), true});
                break;
            }
        }
    }
    for(auto const& point : releases)
    {
        auto* const at{point.instruction};
        auto* const origin{at->getParent()};
        auto* const next{origin->splitBasicBlock(at->getIterator(), "memtag.lease.continue")};
        origin->getTerminator()->eraseFromParent();
        auto* const release{::llvm::BasicBlock::Create(at->getContext(), "memtag.lease.release", origin->getParent(), next)};
        ::llvm::IRBuilder<> builder{origin};
        ::llvm::Value* held{builder.CreateIsNotNull(builder.CreateLoad(length_type, reader))};
        if(point.writer_pending_only)
        {
            auto* const bits{load_llvm_jit_shared_memtag_gate(builder, gate)};
            auto const writer_mask{locks::rwlock_pending_mask() | locks::rwlock_writer_mask()};
            held = builder.CreateAnd(held, builder.CreateIsNotNull(builder.CreateAnd(bits, writer_mask)));
        }
        builder.CreateCondBr(held, release, next);
        builder.SetInsertPoint(release);
        builder.CreateAtomicRMW(::llvm::AtomicRMWInst::Sub, gate, builder.getInt32(locks::rwlock_reader_mask()),
            ::llvm::Align{alignof(::std::atomic_uint)}, ::llvm::AtomicOrdering::Release);
        builder.CreateStore(::llvm::Constant::getNullValue(length_type), reader);
        builder.CreateBr(next);
    }
}
#endif
