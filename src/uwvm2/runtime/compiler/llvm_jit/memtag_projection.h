// Copyright (c) 2026 UlteSoft. Licensed under APL-2.0 (see LICENSE).
#pragma once
#include <uwvm2/extension/memtag/instruction.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/PatternMatch.h>
#include <llvm/Support/KnownBits.h>

namespace uwvm2::runtime::compiler::llvm_jit
{
    // The private managed allocator rejects a misaligned base before returning.
    // Only its normal continuation knows that both addresses begin a granule.
    // In particular this is not an alignment precondition on the host call.
    inline void expose_private_memtag_allocation_alignment(::llvm::Module& module)
    {
        if(!module.getNamedMetadata("uwvm.memtag.preserves.low60")) { return; }
        for(auto& bridge : module)
        {
            if(!bridge.isDeclaration() || !bridge.getReturnType()->isIntegerTy(64u)) { continue; }
            for(auto& argument : bridge.args())
            {
                auto const index{argument.getArgNo()};
                if(argument.getType()!=bridge.getReturnType() ||
                   !bridge.getAttributes().hasParamAttr(index,"uwvm.memtag.aligned.on.return")) { continue; }
                for(auto* user : bridge.users())
                {
                    auto* call{::llvm::dyn_cast<::llvm::CallInst>(user)};
                    if(!call || call->getCalledFunction()!=&bridge || call->getFunctionType()!=bridge.getFunctionType() ||
                       call->isMustTailCall()) { continue; }
                    ::llvm::IRBuilder<> after{call->getNextNode()};
                    constexpr auto mask{::uwvm2::extension::memtag::granule_size-1u};
                    auto mark=[&](::llvm::Value* value)
                    { after.CreateAssumption(after.CreateIsNull(after.CreateAnd(value,after.getInt64(mask)))); };
                    mark(call->getArgOperand(index));
                    mark(call);
                }
            }
        }
    }

    // Keep the original address and returned tag separate during ordinary
    // optimization. Afterwards any remaining full-width reconstruction is
    // exactly the private bridge return, including the other twelve ADM bits.
    inline void fold_private_memtag_pointer_returns(::llvm::Module& module)
    {
        constexpr char property[]{"uwvm.memtag.preserves.low60"};
        if(!module.getNamedMetadata(property)) { return; }
        using namespace ::llvm::PatternMatch;
        constexpr auto high{0xf000000000000000ULL};
        for(auto& bridge : module)
        {
            if(!bridge.isDeclaration() || !bridge.getReturnType()->isIntegerTy(64u)) { continue; }
            for(auto& argument : bridge.args())
            {
                auto const index{argument.getArgNo()};
                if(!bridge.getAttributes().hasParamAttr(index,property)) { continue; }
                for(auto* caller : bridge.users())
                {
                    auto* call{::llvm::dyn_cast<::llvm::CallBase>(caller)};
                    if(!call || call->getCalledFunction()!=&bridge || index>=call->arg_size() ||
                       call->getType()!=bridge.getReturnType()) { continue; }
                    auto* input{call->getArgOperand(index)};
                    for(auto* tag_bits : call->users())
                    {
                        if(!match(tag_bits,m_c_And(m_Specific(call),m_SpecificInt(high)))) { continue; }
                        for(auto* user : ::llvm::make_early_inc_range(tag_bits->users()))
                        {
                            auto* join{::llvm::dyn_cast<::llvm::BinaryOperator>(user)};
                            if(join && match(join,m_c_Or(m_Specific(tag_bits),m_c_And(m_Specific(input),m_SpecificInt(~high)))))
                            {
                                join->replaceAllUsesWith(call);
                                join->eraseFromParent();
                            }
                        }
                    }
                }
            }
        }
    }

    // A bounded array index may overlap the low bits of its tagged base.
    // Ordinary addition is required, but the index cannot affect the tag
    // if the largest possible low-bit sum cannot carry into the tag field.
    struct memtag_projection_pass : ::llvm::PassInfoMixin<memtag_projection_pass>
    {
        ::llvm::PreservedAnalyses run(::llvm::Function& function, ::llvm::FunctionAnalysisManager&)
        {
            auto const& layout{function.getDataLayout()};
            bool changed{};
            for(auto& block : function) for(auto& instruction : block)
            {
                if(instruction.getOpcode() != ::llvm::Instruction::LShr ||
                   !instruction.getMetadata("uwvm.memtag.extract")) { continue; }
                auto* const shift{::llvm::dyn_cast<::llvm::ConstantInt>(instruction.getOperand(1))};
                auto* const add{::llvm::dyn_cast<::llvm::BinaryOperator>(instruction.getOperand(0))};
                if(!shift || !add || add->getOpcode() != ::llvm::Instruction::Add) { continue; }
                auto const width{shift->getBitWidth()};
                auto const start{shift->getLimitedValue()};
                if((width != 32u && width != 64u) || !start || start > width - 4u) { continue; }
                auto const low{::llvm::APInt::getLowBitsSet(width, static_cast<unsigned>(start))};
                auto const left{::llvm::computeKnownBits(add->getOperand(0), layout).getMaxValue()};
                auto const right{::llvm::computeKnownBits(add->getOperand(1), layout).getMaxValue()};
                // Subtraction in the low field avoids overflow in the proof.
                if((left & low).ugt(low - (right & low))) { continue; }
                ::llvm::Value* base{};
                if(right.ule(low)) { base = add->getOperand(0); }
                else if(left.ule(low)) { base = add->getOperand(1); }
                if(!base) { continue; }
                // The discarded low bits of the base can be nonzero even
                // when those of the sum are zero.
                instruction.setIsExact(false);
                instruction.setOperand(0, base);
                changed = true;
            }
            return changed ? ::llvm::PreservedAnalyses::none() : ::llvm::PreservedAnalyses::all();
        }
    };
}
