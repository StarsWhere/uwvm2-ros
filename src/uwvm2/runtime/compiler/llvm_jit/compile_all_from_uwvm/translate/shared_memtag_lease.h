#if (defined(__linux__) || defined(__APPLE__)) && (defined(__x86_64__) || defined(__aarch64__)) && !LLVM_THREAD_SANITIZER_BUILD
inline constexpr char shared_memtag_access_metadata[]{"uwvm.memtag.access"};

[[nodiscard]] inline ::llvm::LoadInst* load_llvm_jit_shared_memtag_gate(
    ::llvm::IRBuilder<>& builder, ::llvm::Value* gate) noexcept
{
    static_assert(sizeof(::std::atomic_uint) == sizeof(::std::uint32_t));
    auto* const load{builder.CreateAlignedLoad(builder.getInt32Ty(), gate, ::llvm::Align{alignof(::std::atomic_uint)})};
    load->setAtomic(::llvm::AtomicOrdering::Monotonic);
    return load;
}

[[nodiscard]] inline bool is_llvm_jit_shared_memtag_lease_boundary(::llvm::Instruction const& instruction) noexcept
{
    if(::llvm::isa<::llvm::PHINode, ::llvm::BranchInst, ::llvm::SwitchInst>(instruction) || instruction.isEHPad()) { return false; }
    auto native_local = [](::llvm::Value const* pointer, ::llvm::Type const* type, ::llvm::Align alignment) noexcept
    {
        if(auto* const slot{::llvm::dyn_cast<::llvm::AllocaInst>(pointer)})
        {
            return slot->isStaticAlloca() && !slot->isArrayAllocation() &&
                slot->getAllocatedType() == type && slot->getAlign() >= alignment;
        }
        // Local Wasm numeric globals (such as $__stack_pointer) are simple
        // non-trapping host slots and never alter linear memory or tag state.
        if(auto* const global{::llvm::dyn_cast<::llvm::GlobalVariable>(pointer)})
        {
            auto const name{global->getName()};
            return global->isDeclaration() && global->getAddressSpace() == 0u &&
                name.contains("_global_") && name.ends_with("_storage");
        }
        return false;
    };
    if(auto* const load{::llvm::dyn_cast<::llvm::LoadInst>(&instruction)})
    {
        if(load->getMetadata("uwvm.host.bound.ptr") != nullptr) { return false; }
        return !load->isSimple() || !native_local(load->getPointerOperand(), load->getType(), load->getAlign());
    }
    if(auto* const store{::llvm::dyn_cast<::llvm::StoreInst>(&instruction)})
    { return !store->isSimple() || !native_local(store->getPointerOperand(), store->getValueOperand()->getType(), store->getAlign()); }
    if(auto* const intrinsic{::llvm::dyn_cast<::llvm::IntrinsicInst>(&instruction)})
    {
        if(!intrinsic->mayReadOrWriteMemory() && ::llvm::isSafeToSpeculativelyExecute(intrinsic)) { return false; }
    }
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
        auto* const weights{point.writer_pending_only ?
            ::llvm::MDBuilder{at->getContext()}.createBranchWeights(1u, 2000u) : nullptr};
        builder.CreateCondBr(held, release, next, weights);
        builder.SetInsertPoint(release);
        if(state.shared_memtag_release_helper != nullptr)
        {
            auto* const rel_call{builder.CreateCall(state.shared_memtag_release_helper)};
            rel_call->setCallingConv(state.shared_memtag_release_helper->getCallingConv());
            rel_call->addFnAttr(::llvm::Attribute::Cold);
        }
        else
        {
            builder.CreateAtomicRMW(::llvm::AtomicRMWInst::Sub, gate, builder.getInt32(locks::rwlock_reader_mask()),
                ::llvm::Align{alignof(::std::atomic_uint)}, ::llvm::AtomicOrdering::Release);
        }
        builder.CreateStore(::llvm::Constant::getNullValue(length_type), reader);
        builder.CreateBr(next);
    }

    // Wrap cold shared-memtag fallback bridges (and any preceding ROS provenance
    // publication) in module-internal PreserveMost trampolines after all callers
    // have attached host ABI metadata and SIMD spill stores/loads.
    ::llvm::SmallVector<::llvm::CallInst*, 32u> cold_bridges{};
    for(auto& block : *state.llvm_function)
    {
        for(auto& inst : block)
        {
            if(auto* const call{::llvm::dyn_cast<::llvm::CallInst>(&inst)})
            {
                if(call->getMetadata("uwvm.memtag.cold_bridge") != nullptr)
                {
                    cold_bridges.push_back(call);
                }
            }
        }
    }
    if(!cold_bridges.empty())
    {
        auto* const llvm_mod{state.llvm_function->getParent()};
        for(auto* bridge : cold_bridges)
        {
            bridge->setMetadata("uwvm.memtag.cold_bridge", nullptr);
            auto* const callee{bridge->getCalledFunction()};
            if(callee == nullptr) { continue; }
            ::llvm::CallInst* pub{};
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
            if(auto* const prev{::llvm::dyn_cast_or_null<::llvm::CallInst>(bridge->getPrevNode())})
            {
                if(prev->arg_size() == 1u && prev->getType()->isVoidTy() && prev->doesNotThrow() &&
                   prev->getCalledFunction() != nullptr)
                {
                    ::llvm::IRBuilder<> probe{prev};
                    auto* const expected_pub{get_llvm_runtime_bridge_function_symbol_value_unwrapped<
                        ::uwvm2::runtime::lib::llvm_jit_publish_ros_provenance>(probe, prev->getFunctionType())};
                    if(expected_pub == prev->getCalledFunction()) { pub = prev; }
                }
            }
#endif
            auto const callee_name_view{::uwvm2::utils::container::u8string_view{
                reinterpret_cast<char8_t const*>(callee->getName().data()), callee->getName().size()}};
            auto const wrap_name_u8{pub != nullptr
                ? ::uwvm2::utils::container::u8concat_uwvm(u8"uwvm.cold.bridge.", callee_name_view, u8".ros")
                : ::uwvm2::utils::container::u8concat_uwvm(u8"uwvm.cold.bridge.", callee_name_view)};
            auto const wrap_name{get_llvm_string_ref(wrap_name_u8)};
            auto* wrap{llvm_mod->getFunction(wrap_name)};
            if(wrap == nullptr)
            {
                ::llvm::SmallVector<::llvm::Type*, 8u> param_tys{};
                if(pub != nullptr) { param_tys.push_back(pub->getArgOperand(0u)->getType()); }
                for(auto* pt : callee->getFunctionType()->params()) { param_tys.push_back(pt); }
                auto* const wrap_ty{::llvm::FunctionType::get(callee->getReturnType(), param_tys, false)};
                wrap = ::llvm::Function::Create(wrap_ty, ::llvm::GlobalValue::InternalLinkage, wrap_name, llvm_mod);
                wrap->setCallingConv(::llvm::CallingConv::PreserveMost);
                wrap->addFnAttr(::llvm::Attribute::NoInline);
                wrap->addFnAttr(::llvm::Attribute::Cold);
                if(callee->doesNotThrow()) { wrap->addFnAttr(::llvm::Attribute::NoUnwind); }
                auto* const wb{::llvm::BasicBlock::Create(bridge->getContext(), "entry", wrap)};
                ::llvm::IRBuilder<> wbuild{wb};
                unsigned arg_offset{};
                if(pub != nullptr)
                {
                    auto* const pub_call{wbuild.CreateCall(pub->getFunctionType(), pub->getCalledFunction(), {wrap->getArg(0u)})};
                    pub_call->setCallingConv(pub->getCallingConv());
                    pub_call->setDoesNotThrow();
                    arg_offset = 1u;
                }
                ::llvm::SmallVector<::llvm::Value*, 8u> wargs{};
                for(unsigned i{arg_offset}, n{static_cast<unsigned>(wrap->arg_size())}; i != n; ++i) { wargs.push_back(wrap->getArg(i)); }
                auto* const fwd{wbuild.CreateCall(callee->getFunctionType(), callee, wargs)};
                fwd->setCallingConv(bridge->getCallingConv());
                fwd->setTailCallKind(::llvm::CallInst::TCK_NoTail);
                if(auto const lease_attr{bridge->getAttributes().getFnAttr(memtag_shared_lease_attribute)}; lease_attr.isValid())
                {
                    fwd->addFnAttr(lease_attr);
                }
                if(auto* const lease_md{bridge->getMetadata(memtag_shared_lease_attribute)})
                {
                    fwd->setMetadata(memtag_shared_lease_attribute, lease_md);
                }
                if(wrap->getReturnType()->isVoidTy()) { wbuild.CreateRetVoid(); }
                else { wbuild.CreateRet(fwd); }
            }
            ::llvm::SmallVector<::llvm::Value*, 8u> call_args{};
            if(pub != nullptr) { call_args.push_back(pub->getArgOperand(0u)); }
            for(unsigned i{}, n{bridge->arg_size()}; i != n; ++i) { call_args.push_back(bridge->getArgOperand(i)); }
            ::llvm::IRBuilder<> cb{bridge};
            auto* const wrap_call{cb.CreateCall(wrap->getFunctionType(), wrap, call_args)};
            wrap_call->setCallingConv(::llvm::CallingConv::PreserveMost);
            wrap_call->addFnAttr(::llvm::Attribute::Cold);
            wrap_call->setTailCallKind(::llvm::CallInst::TCK_NoTail);
            if(!bridge->getType()->isVoidTy()) { bridge->replaceAllUsesWith(wrap_call); }
            bridge->eraseFromParent();
            if(pub != nullptr) { pub->eraseFromParent(); }
        }
    }
}
#endif
