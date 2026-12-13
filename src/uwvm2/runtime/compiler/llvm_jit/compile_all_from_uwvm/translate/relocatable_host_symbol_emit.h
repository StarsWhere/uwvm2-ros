// Included in the lowering details namespace, after the LLVM IR headers.
// A pointer-sized relocation initializes nearby JIT-owned storage. Machine
// instructions address that storage, rather than a possibly far host image.
// The object contains a symbol identity; RuntimeDyld binds its current address
// on every load, including a persistent-cache hit in another process.
[[nodiscard]] inline ::llvm::Value* get_llvm_relocatable_host_symbol_pointer(
    ::llvm::IRBuilder<>& builder, ::llvm::GlobalValue* symbol) noexcept
{
    auto const block{builder.GetInsertBlock()};
    auto const function{block == nullptr ? nullptr : block->getParent()};
    auto const module{function == nullptr ? nullptr : function->getParent()};
    if(symbol == nullptr || module == nullptr || symbol->getParent() != module ||
       !symbol->getType()->isPointerTy() || symbol->getAddressSpace() != 0u ||
       !symbol->isDeclaration() || !symbol->hasExternalLinkage()) [[unlikely]]
    { return nullptr; }

    auto const name{::uwvm2::utils::container::u8concat_uwvm(u8"uwvm.host.binding.",
        ::uwvm2::utils::container::u8string_view{
            reinterpret_cast<char8_t const*>(symbol->getName().data()), symbol->getName().size()})};
    auto const name_ref{get_llvm_string_ref(name)};
    ::llvm::GlobalVariable* carrier{};
    if(auto const existing{module->getNamedValue(name_ref)}; existing != nullptr)
    {
        carrier = ::llvm::dyn_cast<::llvm::GlobalVariable>(existing);
        if(carrier == nullptr || carrier->getValueType() != symbol->getType() ||
           !carrier->hasPrivateLinkage() || carrier->isConstant() || carrier->isThreadLocal() ||
           carrier->getAddressSpace() != 0u || !carrier->hasInitializer() ||
           carrier->getInitializer() != symbol) [[unlikely]]
        { return nullptr; }
    }
    else
    {
        carrier = ::uwvm2::runtime::compiler::llvm_jit::fast_io_support::make_global(*module, symbol->getType(), false,
            ::llvm::GlobalValue::PrivateLinkage, symbol, name_ref);
        carrier->setAlignment(::llvm::Align{alignof(::std::uintptr_t)});
    }
    // Hoist immutable data-owner carrier loads (memory_begin, tag_data,
    // length, gate) once into the function entry block so AArch64/i686/RISC-V
    // loops do not re-execute volatile carrier loads on every memory access.
    bool const hoist_to_entry{::llvm::isa<::llvm::GlobalVariable>(symbol) &&
                              !symbol->getName().starts_with("uwvm.threaded.object.") &&
                              !function->empty()};
    auto& entry_block{function->getEntryBlock()};
    if(hoist_to_entry)
    {
        for(auto& inst : entry_block)
        {
            if(auto* load{::llvm::dyn_cast<::llvm::LoadInst>(&inst)})
            {
                if(load->isVolatile() && load->getType() == symbol->getType() &&
                   (load->getMetadata("uwvm.host.bound.ptr") != nullptr || load->getName().starts_with("uwvm.host.bound.ptr")))
                {
                    auto* ptr_op{load->getPointerOperand()};
                    bool matched{ptr_op == carrier};
                    if(!matched)
                    {
                        if(auto* call{::llvm::dyn_cast<::llvm::CallInst>(ptr_op)};
                           call && call->arg_size() == 1u && call->getArgOperand(0u) == carrier)
                        {
                            matched = true;
                        }
                    }
                    if(matched)
                    {
                        if(builder.GetInsertBlock() == &entry_block &&
                           builder.GetInsertPoint() != entry_block.end() &&
                           !load->comesBefore(&*builder.GetInsertPoint()))
                        {
                            auto next_it{load->getIterator()};
                            ++next_it;
                            builder.SetInsertPoint(&entry_block, next_it);
                        }
                        return load;
                    }
                }
            }
        }
    }
    ::llvm::IRBuilder<> entry_builder{&entry_block, entry_block.getFirstInsertionPt()};
    auto& emit_builder{hoist_to_entry ? entry_builder : builder};
    ::llvm::Value* location{carrier};
    auto const triple{::llvm::Triple{module->getTargetTriple()}};
    bool riscv_pc_relative{triple.isRISCV()};
#if defined(__riscv)
    // Full-module emission installs the TargetMachine triple after lowering.
    // An absent triple still denotes this executable's native target.
    if(triple.getArch() == ::llvm::Triple::UnknownArch) { riscv_pc_relative = true; }
#endif
    if(riscv_pc_relative)
    {
        // Static RISC-V MCJIT otherwise chooses absolute HI20/LO12 for the
        // carrier itself, truncating a JIT allocation above 4 GiB. `lla`
        // requires only supported PCREL_HI20/LO12_I relocations to nearby
        // JIT storage; the following load has no LO12_S relocation.
        auto const type{::llvm::FunctionType::get(carrier->getType(), {carrier->getType()}, false)};
        auto const address{::llvm::InlineAsm::get(type, "lla $0, $1", "=r,i", false)};
        auto const call{emit_builder.CreateCall(address, {carrier}, "uwvm.host.binding.addr")};
        call->setDoesNotAccessMemory();
        call->setDoesNotThrow();
        location = call;
    }
    auto const pointer{emit_builder.CreateLoad(symbol->getType(), location, "uwvm.host.bound.ptr")};
    pointer->setMetadata("uwvm.host.bound.ptr", ::llvm::MDNode::get(emit_builder.getContext(), {}));
    // Folding this load would restore the target's unsupported far data/call
    // relocation. Volatile preserves the nearby load through O1/O2/O3.
    pointer->setVolatile(true);
    pointer->setAlignment(::llvm::Align{alignof(::std::uintptr_t)});
    return pointer;
}
