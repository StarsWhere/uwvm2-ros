// In the native threaded compiler this operand already covers the complete
// authorized guest span. Use a native move that accepts byte alignment and
// accesses exactly the indicated bytes. A racing plain Wasm access may tear across
// bytes. Each byte still comes from a real write. Keep the effect opaque to
// LLVM's data-race rules and ordered with the surrounding checks and effects.
// Wasm atomic opcodes use their separate, naturally aligned SC instructions.
[[nodiscard]] inline ::llvm::InlineAsm* threaded_scalar_move(::llvm::Type* type, bool store, bool region = false) noexcept
{
#if defined(__linux__) && !LLVM_THREAD_SANITIZER_BUILD && (defined(__x86_64__) || defined(__i386__) || (defined(__AARCH64EL__) && defined(__ARM_FEATURE_UNALIGNED)))
    // The narrow target qualifies these moves only inside a pinned reader region.
    if constexpr(sizeof(void*) == 4u) { if(!region) { return nullptr; } }
    // The private child selects its native target after initial IR admission.
    // Instrumented builds retain byte atomics visible to the JIT TSan pass.
    if(type == nullptr) { return nullptr; }
    char const* instruction{};
    char const* constraints{};
#if defined(__AARCH64EL__)
    // Only ordinary Linux user data inside the pinned reader region is
    // admitted here. Q addresses the exact checked byte span through one
    // base register. Atomic opcodes and physical MTE keep their own paths.
    if(!region || !type->isIntegerTy()) { return nullptr; }
    switch(type->getIntegerBitWidth())
    {
        case 16u: instruction = store ? "strh ${1:w}, $0" : "ldrh ${0:w}, $1"; break;
        case 32u: instruction = store ? "str ${1:w}, $0" : "ldr ${0:w}, $1"; break;
        case 64u: instruction = store ? "str ${1:x}, $0" : "ldr ${0:x}, $1"; break;
        default: return nullptr;
    }
    constraints = store ? "=*Q,r,~{memory}" : "=r,*Q";
#else
    if(auto* vec{::llvm::dyn_cast<::llvm::FixedVectorType>(type)})
    {
        if constexpr(sizeof(void*) != 8u) { return nullptr; }
        if(!region || !vec->getElementType()->isIntegerTy(8u) || vec->getNumElements() != 16u) { return nullptr; }
        instruction = "movups $1, $0";
        constraints = store ? "=*m,x,~{memory}" : "=x,*m";
    }
    else if(type->isIntegerTy())
    {
        switch(type->getIntegerBitWidth())
        {
            case 16u: instruction = "movw $1, $0"; break;
            case 32u: instruction = "movl $1, $0"; break;
            case 64u:
                if constexpr(sizeof(void*) != 8u) { return nullptr; }
                instruction = "movq $1, $0"; break;
            default: return nullptr;
        }
        constraints = store ? "=*m,r,~{memory}" : "=r,*m";
    }
    else { return nullptr; }
#endif
    auto& context{type->getContext()};
    auto* pointer{::llvm::PointerType::getUnqual(context)};
    auto* signature{store ? ::llvm::FunctionType::get(::llvm::Type::getVoidTy(context), {pointer, type}, false)
                          : ::llvm::FunctionType::get(type, {pointer}, false)};
    return ::llvm::InlineAsm::get(signature, instruction, constraints, true);
#else
    static_cast<void>(type);
    static_cast<void>(store);
    static_cast<void>(region);
    return nullptr;
#endif
}

[[nodiscard]] inline ::llvm::CallInst* emit_threaded_scalar_move(::llvm::IRBuilder<>& builder, ::llvm::Value* pointer,
    ::llvm::Type* type, ::llvm::Value* stored = nullptr, bool region = false) noexcept
{
    auto* move{threaded_scalar_move(type, stored != nullptr,region)};
    if(move == nullptr) { return nullptr; }
    auto* call{stored ? builder.CreateCall(move->getFunctionType(), move, {pointer, stored})
                      : builder.CreateCall(move->getFunctionType(), move, {pointer}, "threaded.plain.load")};
    call->addParamAttr(0u, ::llvm::Attribute::get(builder.getContext(), ::llvm::Attribute::ElementType, type));
    call->setDoesNotThrow();
    if(stored == nullptr) { call->setOnlyReadsMemory(); }
    return call;
}

[[nodiscard]] inline bool is_threaded_scalar_move(::llvm::CallBase const& call) noexcept
{
    if(!call.isInlineAsm() || call.arg_empty()) { return false; }
    auto* move{threaded_scalar_move(call.getParamElementType(0u), call.getType()->isVoidTy(),true)};
    return move != nullptr && call.getCalledOperand() == move && call.getFunctionType() == move->getFunctionType();
}
