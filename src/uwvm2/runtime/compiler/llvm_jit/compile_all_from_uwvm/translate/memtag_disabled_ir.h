/*************************************************************
 * UlteSoft WebAssembly Virtual Machine (Version 2)           *
 * Copyright (c) 2025-present UlteSoft. All rights reserved.   *
 * Licensed under the APL-2.0 License (see LICENSE file).      *
 *************************************************************/
#pragma once
#ifndef UWVM_MODULE
# include <cstdint>
# include <span>
# include <llvm/IR/IRBuilder.h>
# include <uwvm2/extension/memtag/instruction.h>
#endif
#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif
UWVM_MODULE_EXPORT namespace uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details
{
    struct disabled_memtag_ir_result
    {
        bool valid{};
        ::llvm::Value* value{};
    };

    // Tag-only operations fold without a shadow or runtime flag test. Preserve
    // the ADM address mask on subtraction and lower zeroing to a bounded fill.
    template<typename EmitZero>
    [[nodiscard]] inline disabled_memtag_ir_result emit_disabled_memtag_ir(
        ::llvm::IRBuilder<>& builder, ::uwvm2::extension::memtag::opcode operation,
        ::llvm::IntegerType* address_type, ::std::span<::llvm::Value* const> arguments,
        EmitZero&& emit_zero, ::std::uint64_t address_mask = UINT64_MAX) noexcept
    {
        namespace mt = ::uwvm2::extension::memtag;
        auto const* descriptor{mt::find_instruction(static_cast<unsigned>(operation))};
        if(descriptor == nullptr || arguments.size() != descriptor->operand_count ||
           address_type == nullptr || (address_type->getBitWidth() != 32u && address_type->getBitWidth() != 64u))
        { return {}; }
        for(auto const argument : arguments)
        { if(argument == nullptr || argument->getType() != address_type) { return {}; } }
        if(operation == mt::opcode::add) { return {}; } // Published undefined placeholder.
        if(operation == mt::opcode::status || operation == mt::opcode::extract || operation == mt::opcode::tagbits)
        { return {true, ::llvm::ConstantInt::get(address_type, 0u)}; }
        if(operation == mt::opcode::startbit)
        { return {true, ::llvm::ConstantInt::get(address_type, address_type->getBitWidth())}; }
        if(operation == mt::opcode::sub)
        {
            auto const left{arguments[0]}, right{arguments[1]};
            auto* const mask{::llvm::ConstantInt::get(address_type,address_mask)};
            return {true, mask->isAllOnesValue() ? builder.CreateSub(left,right) :
                builder.CreateSub(builder.CreateAnd(left,mask),builder.CreateAnd(right,mask))};
        }
        if(descriptor->zeroes_memory && !emit_zero(arguments[0], arguments[1])) { return {}; }
        return {true, descriptor->result_count == 0u ? nullptr : arguments[0]};
    }
}
