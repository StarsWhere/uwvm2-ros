// Caller must prove the complete data range before using this tag proof.
#pragma once
#ifndef UWVM_MODULE
# include <cstddef>
# include <cstdint>
# include <uwvm2/extension/memtag/instruction.h>
# include <llvm/Config/llvm-config.h>
# include <llvm/IR/Constants.h>
# include <llvm/IR/IRBuilder.h>
# include <llvm/IR/Instructions.h>
# include <llvm/IR/Module.h>
# include <llvm/IR/MDBuilder.h>
# include <llvm/TargetParser/Triple.h>
#endif
#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif
UWVM_MODULE_EXPORT namespace uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details
{
    // Disjoint host memory domains: guest linear bytes, software shadow tags,
    // and the live byte-length slot live in separate reservations/objects.
    // Opaque runtime/memtag/grow bridges still clobber all TBAA domains.
    [[nodiscard]] inline ::llvm::MDNode* get_llvm_jit_tbaa_access_tag(::llvm::LLVMContext& context,
        char const* scalar_name) noexcept
    {
        ::llvm::MDBuilder md{context};
        auto* const root{md.createTBAARoot("uwvm.tbaa.root")};
        auto* const scalar{md.createTBAAScalarTypeNode(scalar_name, root)};
        return md.createTBAAStructTagNode(scalar, scalar, 0u);
    }

    // A successful private claim validated the complete byte range against the
    // live mapping. This witness is used only during translation of this block.
    inline void mark_private_claim_span(::llvm::Value* value, ::std::uint64_t memory_index,
        ::std::uint64_t length, ::llvm::IRBuilder<>& b) noexcept
    {
        if(auto* result=::llvm::dyn_cast_or_null<::llvm::Instruction>(value);
           result && result->getParent()==b.GetInsertBlock() && length)
        {
            result->setMetadata("uwvm.private.claim.span",::llvm::MDNode::get(b.getContext(),{
                ::llvm::ConstantAsMetadata::get(b.getInt64(memory_index)),
                ::llvm::ConstantAsMetadata::get(b.getInt64(length))}));
        }
    }

    // local.tee leaves the exact result on the Wasm operand stack. Permit its
    // simple store to a native local. Calls, writes elsewhere, a new block or
    // a reloaded value all require the ordinary bounds proof.
    [[nodiscard]] inline bool within_adjacent_private_claim(::llvm::IRBuilder<>& b, ::llvm::Value* address,
        ::std::uint64_t memory_index, ::std::uint64_t offset, ::std::size_t bytes) noexcept
    {
        auto* block=b.GetInsertBlock();
        auto* definition=::llvm::dyn_cast_or_null<::llvm::Instruction>(address);
        if(!block || !bytes || !definition || definition->getParent()!=block) { return false; }
        auto const* proof=definition->getMetadata("uwvm.private.claim.span");
        if(!proof) { return false; }
        auto it=b.GetInsertPoint();
        for(unsigned remaining{12u}; remaining && it!=block->begin(); --remaining)
        {
            auto& inst=*--it;
            if(&inst==definition)
            {
                auto const* index=::llvm::mdconst::extract<::llvm::ConstantInt>(proof->getOperand(0));
                auto const extent=::llvm::mdconst::extract<::llvm::ConstantInt>(proof->getOperand(1))->getZExtValue();
                return index->equalsInt(memory_index) && offset<=extent && bytes<=extent-offset;
            }
            if(auto* store=::llvm::dyn_cast<::llvm::StoreInst>(&inst))
            {
                if(!store->isSimple() || !::llvm::isa<::llvm::AllocaInst>(store->getPointerOperand())) { return false; }
            }
            else if(::llvm::isa<::llvm::CallBase>(inst) || inst.mayHaveSideEffects() || inst.isTerminator())
            { return false; }
        }
        return false;
    }

    // The caller proves ordinary bounds and supplies a canonical, untagged
    // native mapping. A true witness is native allocator metadata, never a
    // Guest alignment hint or pointer value. Integer addition is deliberately
    // wrapping IR: even invalid inputs cannot manufacture poison/inbounds UB.
    [[nodiscard]] inline ::llvm::Value* emit_memtag_hardware_pointer(::llvm::IRBuilder<>& b,
        ::llvm::Value* base,::llvm::Value* raw,::llvm::Value* checked_pointer,
        unsigned guest_tag_start,bool canonical_owner) noexcept
    {
        if(!base || !raw || !checked_pointer || !base->getType()->isPointerTy() ||
           !checked_pointer->getType()->isPointerTy() ||
           (!raw->getType()->isIntegerTy(32u) && !raw->getType()->isIntegerTy(64u)) ||
           guest_tag_start > raw->getType()->getIntegerBitWidth()-4u ||
           b.GetInsertBlock()->getModule()->getDataLayout().getPointerSizeInBits()!=64u) { return nullptr; }
        auto* const i64{b.getInt64Ty()};
        // Select four raw guest bits. The direct memory64 layout needs only a mask.
        constexpr auto host_start{::uwvm2::extension::memtag::arm_mte_layout.host_start};
        auto* tag{b.CreateAnd(b.CreateZExtOrTrunc(raw,i64),UINT64_C(15) << guest_tag_start)};
        if(guest_tag_start < host_start) { tag=b.CreateShl(tag,host_start-guest_tag_start); }
        else if(guest_tag_start > host_start) { tag=b.CreateLShr(tag,guest_tag_start-host_start); }
        auto* address{b.CreatePtrToInt(checked_pointer,i64)};
        if(!canonical_owner) { address=b.CreateAnd(address,b.getInt64(0x00ffffffffffffffull)); }
        return b.CreateIntToPtr(b.CreateOr(address,tag),
            checked_pointer->getType(),"memory.hardware.tagged");
    }

    struct llvm_jit_phi_opaque_low4_bits
    {
        ::std::uint8_t zero{};
        ::std::uint8_t one{};
    };

    [[nodiscard]] constexpr llvm_jit_phi_opaque_low4_bits llvm_jit_phi_opaque_add_low4(
        llvm_jit_phi_opaque_low4_bits a, llvm_jit_phi_opaque_low4_bits b, bool carry_in_one) noexcept
    {
        llvm_jit_phi_opaque_low4_bits res{};
        bool cz{!carry_in_one}, co{carry_in_one};
        for(unsigned bit{}; bit < 4u; ++bit)
        {
            bool const lz{((a.zero >> bit) & 1u) != 0u};
            bool const lo{((a.one >> bit) & 1u) != 0u};
            bool const rz{((b.zero >> bit) & 1u) != 0u};
            bool const ro{((b.one >> bit) & 1u) != 0u};
            bool s0{}, s1{}, nc0{}, nc1{};
            for(unsigned l{}; l < 2u; ++l)
            {
                if((l == 0u && lo) || (l == 1u && lz)) { continue; }
                for(unsigned r{}; r < 2u; ++r)
                {
                    if((r == 0u && ro) || (r == 1u && rz)) { continue; }
                    for(unsigned c{}; c < 2u; ++c)
                    {
                        if((c == 0u && co) || (c == 1u && cz)) { continue; }
                        unsigned const sum{l + r + c};
                        if((sum & 1u) != 0u) { s1 = true; } else { s0 = true; }
                        if((sum >> 1u) != 0u) { nc1 = true; } else { nc0 = true; }
                    }
                }
            }
            if(!s1) { res.zero = static_cast<::std::uint8_t>(res.zero | (1u << bit)); }
            if(!s0) { res.one = static_cast<::std::uint8_t>(res.one | (1u << bit)); }
            cz = !nc1;
            co = !nc0;
        }
        return res;
    }

    // Sound 4-bit low-offset analysis that treats every PHINode as opaque so
    // backedges with yet-unpopulated incoming values never under-approximate.
    [[nodiscard]] inline llvm_jit_phi_opaque_low4_bits llvm_jit_phi_opaque_known_low_bits(
        ::llvm::Value const* value, unsigned budget = 32u) noexcept
    {
        if(value == nullptr || budget == 0u || !value->getType()->isIntegerTy()) { return {}; }
        unsigned const bw{value->getType()->getIntegerBitWidth()};
        if(bw == 0u || ::llvm::isa<::llvm::PHINode>(value)) { return {}; }
        if(auto const* const ci{::llvm::dyn_cast<::llvm::ConstantInt>(value)})
        {
            auto const v{static_cast<::std::uint8_t>(ci->getZExtValue() & 0xfu)};
            if(bw >= 4u) { return {static_cast<::std::uint8_t>((~v) & 0xfu), v}; }
            auto const m{static_cast<::std::uint8_t>((1u << bw) - 1u)};
            return {static_cast<::std::uint8_t>((~v) & m), static_cast<::std::uint8_t>(v & m)};
        }
        if(auto const* const zext{::llvm::dyn_cast<::llvm::ZExtInst>(value)})
        {
            auto const sbw{zext->getSrcTy()->getIntegerBitWidth()};
            auto const sub{llvm_jit_phi_opaque_known_low_bits(zext->getOperand(0u), budget - 1u)};
            if(sbw >= 4u) { return sub; }
            auto const m{static_cast<::std::uint8_t>((1u << sbw) - 1u)};
            return {static_cast<::std::uint8_t>((sub.zero & m) | ((~m) & 0xfu)), static_cast<::std::uint8_t>(sub.one & m)};
        }
        if(auto const* const sext{::llvm::dyn_cast<::llvm::SExtInst>(value)})
        {
            if(sext->getSrcTy()->getIntegerBitWidth() >= 4u)
            { return llvm_jit_phi_opaque_known_low_bits(sext->getOperand(0u), budget - 1u); }
            return {};
        }
        if(auto const* const trunc{::llvm::dyn_cast<::llvm::TruncInst>(value)})
        {
            if(bw >= 4u) { return llvm_jit_phi_opaque_known_low_bits(trunc->getOperand(0u), budget - 1u); }
            return {};
        }
        if(auto const* const sel{::llvm::dyn_cast<::llvm::SelectInst>(value)})
        {
            auto const t{llvm_jit_phi_opaque_known_low_bits(sel->getTrueValue(), budget - 1u)};
            auto const f{llvm_jit_phi_opaque_known_low_bits(sel->getFalseValue(), budget - 1u)};
            return {static_cast<::std::uint8_t>(t.zero & f.zero), static_cast<::std::uint8_t>(t.one & f.one)};
        }
        auto const* const bin{::llvm::dyn_cast<::llvm::BinaryOperator>(value)};
        if(bin == nullptr || bw < 4u) { return {}; }
        auto const lhs{llvm_jit_phi_opaque_known_low_bits(bin->getOperand(0u), budget - 1u)};
        switch(bin->getOpcode())
        {
            case ::llvm::Instruction::And:
            {
                auto const rhs{llvm_jit_phi_opaque_known_low_bits(bin->getOperand(1u), budget - 1u)};
                return {static_cast<::std::uint8_t>((lhs.zero | rhs.zero) & 0xfu),
                        static_cast<::std::uint8_t>(lhs.one & rhs.one)};
            }
            case ::llvm::Instruction::Or:
            {
                auto const rhs{llvm_jit_phi_opaque_known_low_bits(bin->getOperand(1u), budget - 1u)};
                return {static_cast<::std::uint8_t>(lhs.zero & rhs.zero),
                        static_cast<::std::uint8_t>((lhs.one | rhs.one) & 0xfu)};
            }
            case ::llvm::Instruction::Xor:
            {
                auto const rhs{llvm_jit_phi_opaque_known_low_bits(bin->getOperand(1u), budget - 1u)};
                return {static_cast<::std::uint8_t>(((lhs.zero & rhs.zero) | (lhs.one & rhs.one)) & 0xfu),
                        static_cast<::std::uint8_t>(((lhs.zero & rhs.one) | (lhs.one & rhs.zero)) & 0xfu)};
            }
            case ::llvm::Instruction::Shl:
            {
                auto const* const sh{::llvm::dyn_cast<::llvm::ConstantInt>(bin->getOperand(1u))};
                if(sh == nullptr || sh->getZExtValue() >= bw) { return {}; }
                auto const s{static_cast<unsigned>(sh->getZExtValue())};
                if(s >= 4u) { return {0xfu, 0u}; }
                auto const fill{static_cast<::std::uint8_t>((1u << s) - 1u)};
                return {static_cast<::std::uint8_t>(((lhs.zero << s) | fill) & 0xfu),
                        static_cast<::std::uint8_t>((lhs.one << s) & 0xfu)};
            }
            case ::llvm::Instruction::Add:
                return llvm_jit_phi_opaque_add_low4(lhs, llvm_jit_phi_opaque_known_low_bits(bin->getOperand(1u), budget - 1u), false);
            case ::llvm::Instruction::Sub:
            {
                auto const rhs{llvm_jit_phi_opaque_known_low_bits(bin->getOperand(1u), budget - 1u)};
                return llvm_jit_phi_opaque_add_low4(lhs, {rhs.one, rhs.zero}, true);
            }
            case ::llvm::Instruction::Mul:
            {
                auto const rhs{llvm_jit_phi_opaque_known_low_bits(bin->getOperand(1u), budget - 1u)};
                auto const low_tz{[](llvm_jit_phi_opaque_low4_bits x) constexpr noexcept -> unsigned
                {
                    unsigned tz{};
                    while(tz < 4u && ((x.zero >> tz) & 1u) != 0u) { ++tz; }
                    return tz;
                }};
                unsigned const tz{low_tz(lhs) + low_tz(rhs)};
                auto const z{tz >= 4u ? static_cast<::std::uint8_t>(0xfu) : static_cast<::std::uint8_t>((1u << tz) - 1u)};
                return {z, static_cast<::std::uint8_t>((lhs.one & rhs.one) & 1u)};
            }
            default:
                return {};
        }
    }

    [[nodiscard]] inline ::std::uint64_t llvm_jit_phi_opaque_max_low_granule_offset(
        ::llvm::Value const* value, unsigned budget = 32u) noexcept
    {
        auto const known{llvm_jit_phi_opaque_known_low_bits(value, budget)};
        return static_cast<::std::uint64_t>((~known.zero) & 0xfu);
    }

    // One byte per16-byte granule. A <=16-byte access touches at most two
    // granules; check both BEFORE any data load/store, including unaligned SIMD.
    // offset is a nonwrapping u64, within the SAME stable native owner as tags.
    // Failure callback receives raw pointer, granule starting BYTE offset and
    // pointer/stored tags. Synchronous failure must terminate its IR block;
    // deferred failure may return and rejoins the checked data access below.
    // No data pointer escapes this helper.
    template<typename Failure>
    [[nodiscard]] inline bool emit_memtag_scalar_check(::llvm::IRBuilder<>& b,
        ::llvm::Value* tags, ::llvm::Value* raw, ::llvm::Value* offset,
        ::std::size_t bytes, bool shared, Failure&& fail,
        ::llvm::Value* private_data = nullptr, ::std::uint64_t immutable_minimum = 0,
        bool deferred_fault=false, ::std::uint8_t comparison_mask=0xffu, unsigned tag_start=0u,
        bool readable_lookahead=false) noexcept
    {
        if(!tags || !raw || !offset || bytes==0u || bytes>16u ||
           !tags->getType()->isPointerTy() || !offset->getType()->isIntegerTy(64u) ||
           (!raw->getType()->isIntegerTy(32u) && !raw->getType()->isIntegerTy(64u))) {return false;}
        auto const bits{b.GetInsertBlock()->getModule()->getDataLayout().getPointerSizeInBits()};
        if(bits!=32u && bits!=64u) {return false;}
        if(comparison_mask==0u) { return true; } // Authenticated active MTE mapping checks the complete 4-bit tag.
        if(!tag_start) { tag_start=raw->getType()->getIntegerBitWidth()-4u; }
        auto* const shifted{b.CreateLShr(raw,tag_start)};
        if(auto* shift{::llvm::dyn_cast<::llvm::BinaryOperator>(shifted)})
        {
            // The optimizer may simplify this integer projection once the
            // complete function, including loop backedges, is available.
            b.GetInsertBlock()->getModule()->getOrInsertNamedMetadata("uwvm.memtag.extract");
            shift->setMetadata("uwvm.memtag.extract", ::llvm::MDNode::get(b.getContext(), {}));
        }
        auto* const raw_tag_byte{b.CreateTrunc(shifted,b.getInt8Ty(),"memtag.pointer")};
        auto* const tag{tag_start + 4u == raw->getType()->getIntegerBitWidth() ?
            static_cast<::llvm::Value*>(raw_tag_byte) :
            b.CreateAnd(raw_tag_byte,b.getInt8(15u),"memtag.pointer.mask")};
        // The complete byte span already fits this native data mapping. On a
        // narrow host discard the proven-zero high bits before the shift.
        auto const native_offset{b.CreateZExtOrTrunc(offset,b.getIntNTy(bits))};
        auto const first{b.CreateLShr(native_offset,4u,"memtag.first")};
#if LLVM_VERSION_MAJOR >= 21
        auto const target_arch{b.GetInsertBlock()->getModule()->getTargetTriple().getArch()};
#else
        auto const target_arch{::llvm::Triple{b.GetInsertBlock()->getModule()->getTargetTriple()}.getArch()};
#endif
        bool is_x86_64{target_arch==::llvm::Triple::x86_64};
#if defined(__x86_64__) || defined(_M_X64)
        if(target_arch==::llvm::Triple::UnknownArch) { is_x86_64=true; }
#endif
        bool const reload_fault_color{!shared && !deferred_fault && comparison_mask==0xffu && private_data && immutable_minimum && is_x86_64};
        // Translator-owned witness: the stable tag and data reservations are
        // disjoint, private execution cannot retag concurrently, and the
        // declared minimum remains committed across restore/growth.
        if(!deferred_fault && comparison_mask==0xffu && !shared && bits==64u && private_data && immutable_minimum)
        {
            auto* const tag_global{::llvm::dyn_cast<::llvm::GlobalVariable>(tags->stripPointerCasts())};
            auto* const data_global{::llvm::dyn_cast<::llvm::GlobalVariable>(private_data->stripPointerCasts())};
            if(tag_global && data_global && tag_global!=data_global)
                tag_global->setMetadata("uwvm.memtag.private.minimum.v1", ::llvm::MDNode::get(b.getContext(), {
                    ::llvm::ConstantAsMetadata::get(b.getInt32(1u)),
                    ::llvm::ValueAsMetadata::get(tag_global),
                    ::llvm::ValueAsMetadata::get(data_global),
                    ::llvm::ConstantAsMetadata::get(b.getInt64(immutable_minimum))}));
        }
        auto* const shadow_tbaa{get_llvm_jit_tbaa_access_tag(b.getContext(), "uwvm.tbaa.memtag_shadow")};
        bool needs_two_granules{bytes>1u};
        auto const memtag_ir_has_no_phi_dependencies{
            [](auto const& self, ::llvm::Value const* value, unsigned budget) noexcept -> bool
            {
                if(value == nullptr || budget == 0u) { return false; }
                if(::llvm::isa<::llvm::PHINode>(value)) { return false; }
                auto const* const inst{::llvm::dyn_cast<::llvm::Instruction>(value)};
                if(inst == nullptr) { return true; }
                for(::llvm::Value const* op : inst->operands())
                {
                    if(!self(self, op, budget - 1u)) { return false; }
                }
                return true;
            }};
        if(needs_two_granules)
        {
            constexpr ::std::uint64_t granule{16u};
            if(auto* const fixed_offset{::llvm::dyn_cast<::llvm::ConstantInt>(offset)})
            { needs_two_granules=(fixed_offset->getZExtValue() & (granule-1u)) + bytes > granule; }
            else if(memtag_ir_has_no_phi_dependencies(memtag_ir_has_no_phi_dependencies, offset, 32u))
            {
                auto const known{::llvm::computeKnownBits(offset, b.GetInsertBlock()->getModule()->getDataLayout())};
                needs_two_granules=(known.getMaxValue().getZExtValue() & (granule-1u)) + bytes > granule;
            }
            else
            {
                needs_two_granules = llvm_jit_phi_opaque_max_low_granule_offset(offset) + bytes > granule;
            }
        }
        if(!deferred_fault && needs_two_granules)
        {
            auto* const first_cell{b.CreateGEP(b.getInt8Ty(),tags,first,"memtag.first.cell")};
            auto* const last{b.CreateLShr(b.CreateAdd(native_offset,b.getIntN(bits,bytes-1u),"",bits==64u),4u,"memtag.last")};
            auto* const last_cell{b.CreateGEP(b.getInt8Ty(),tags,last,"memtag.last.cell")};
            auto* const first_tag{b.CreateAlignedLoad(b.getInt8Ty(),first_cell,::llvm::Align{1u})};
            auto* const last_tag{b.CreateAlignedLoad(b.getInt8Ty(),last_cell,::llvm::Align{1u})};
            if(shared)
            {
                first_tag->setAtomic(::llvm::AtomicOrdering::Monotonic);
                last_tag->setAtomic(::llvm::AtomicOrdering::Monotonic);
            }
            else
            {
                first_tag->setMetadata(::llvm::LLVMContext::MD_tbaa,shadow_tbaa);
                last_tag->setMetadata(::llvm::LLVMContext::MD_tbaa,shadow_tbaa);
            }
            auto* const diff{b.CreateOr(b.CreateXor(first_tag,tag),b.CreateXor(last_tag,tag))};
            auto* const masked{comparison_mask==0xffu ? diff : b.CreateAnd(diff,b.getInt8(comparison_mask))};
            auto* const mismatch{b.CreateICmpNE(masked,b.getInt8(0u))};
            auto* const function{b.GetInsertBlock()->getParent()};
            auto* const bad{::llvm::BasicBlock::Create(b.getContext(),"memtag.wide.mismatch",function)};
            auto* const good{::llvm::BasicBlock::Create(b.getContext(),"memtag.wide.matches",function)};
            b.CreateCondBr(mismatch,bad,good,::llvm::MDBuilder{b.getContext()}.createBranchWeights(1u,2000u));
            b.SetInsertPoint(bad);
            auto* const check_first{reload_fault_color ?
                b.CreateAlignedLoad(b.getInt8Ty(),first_cell,::llvm::Align{1u},true) : first_tag};
            auto* const first_diff{comparison_mask==0xffu ? b.CreateXor(check_first,tag) :
                b.CreateAnd(b.CreateXor(check_first,tag),b.getInt8(comparison_mask))};
            auto* const first_bad{b.CreateICmpNE(first_diff,b.getInt8(0u))};
            auto* const failing_granule{b.CreateSelect(first_bad,first,last)};
            ::llvm::Value* reported{};
            if(reload_fault_color)
            {
                auto* const cell{b.CreateGEP(b.getInt8Ty(),tags,failing_granule)};
                reported=b.CreateAlignedLoad(b.getInt8Ty(),cell,::llvm::Align{1u},true);
            }
            else
            {
                reported=b.CreateSelect(first_bad,first_tag,last_tag);
            }
            fail(b.CreateZExtOrTrunc(raw,b.getInt64Ty()),b.CreateShl(b.CreateZExtOrTrunc(failing_granule,b.getInt64Ty()),4u),
                b.CreateZExt(tag,b.getInt32Ty()),b.CreateZExt(reported,b.getInt32Ty()));
            if(b.GetInsertBlock()->empty() || !b.GetInsertBlock()->back().isTerminator()) { return false; }
            b.SetInsertPoint(good);
            return true;
        }
        if(false && reload_fault_color && (bytes==16u || (readable_lookahead && bytes==8u)))
        {
            auto* const first_cell{b.CreateGEP(b.getInt8Ty(),tags,first)};
            auto const last_granule = [&]() noexcept
            { return b.CreateLShr(b.CreateAdd(native_offset,b.getInt64(bytes-1u)),4u); };
            ::llvm::Value* mismatch{};
            if(readable_lookahead)
            {
                // Bounds prove the actual granules; the owner's extra byte
                // makes this word readable even at the last prepared tag.
                // Equal neighboring tags prove success with one comparison.
                // Only a mismatch needs to resolve the optional second byte.
                auto* const stored{b.CreateAlignedLoad(b.getInt16Ty(),first_cell,::llvm::Align{1u})};
                auto* const expected{b.CreateMul(b.CreateZExt(tag,b.getInt16Ty()),b.getInt16(0x0101u))};
                mismatch=b.CreateICmpNE(stored,expected);
            }
            else
            {
                auto* const last_cell{b.CreateGEP(b.getInt8Ty(),tags,last_granule())};
                auto* const first_tag{b.CreateAlignedLoad(b.getInt8Ty(),first_cell,::llvm::Align{1u})};
                auto* const last_tag{b.CreateAlignedLoad(b.getInt8Ty(),last_cell,::llvm::Align{1u})};
                mismatch=b.CreateOr(b.CreateICmpNE(tag,first_tag),b.CreateICmpNE(tag,last_tag));
            }
            auto* const function{b.GetInsertBlock()->getParent()};
            auto* const bad{::llvm::BasicBlock::Create(b.getContext(),"memtag.wide.mismatch",function)};
            auto* const good{::llvm::BasicBlock::Create(b.getContext(),"memtag.wide.matches",function)};
            b.CreateCondBr(mismatch,bad,good,::llvm::MDBuilder{b.getContext()}.createBranchWeights(1u,2000u));
            b.SetInsertPoint(bad);
            auto* const check_first{b.CreateAlignedLoad(b.getInt8Ty(),first_cell,::llvm::Align{1u},true)};
            auto* const first_bad{b.CreateICmpNE(check_first,tag)};
            if(readable_lookahead)
            {
                // The next byte can belong to a different allocation or be
                // padding. A contained access checks only its first granule.
                auto* const low{b.CreateAnd(b.CreateTrunc(native_offset,b.getInt8Ty()),b.getInt8(15u))};
                auto* const crosses{b.CreateICmpUGT(low,b.getInt8(16u-bytes))};
                auto* const report{::llvm::BasicBlock::Create(b.getContext(),"memtag.wide.report",function)};
                b.CreateCondBr(b.CreateOr(first_bad,crosses),report,good);
                b.SetInsertPoint(report);
            }
            auto* const failing_granule{b.CreateSelect(first_bad,first,last_granule())};
            auto* const cell{b.CreateGEP(b.getInt8Ty(),tags,failing_granule)};
            auto* const reported{b.CreateAlignedLoad(b.getInt8Ty(),cell,::llvm::Align{1u},true)};
            fail(b.CreateZExtOrTrunc(raw,b.getInt64Ty()),b.CreateShl(failing_granule,4u),
                b.CreateZExt(tag,b.getInt32Ty()),b.CreateZExt(reported,b.getInt32Ty()));
            if(b.GetInsertBlock()->empty() || !b.GetInsertBlock()->back().isTerminator()) { return false; }
            b.SetInsertPoint(good);
            return true;
        }
        auto const check{[&](::llvm::Value* granule) noexcept
        {
            auto const address{b.CreateGEP(b.getInt8Ty(),tags,granule,"memtag.address")};
            auto const stored{b.CreateLoad(b.getInt8Ty(),address,"memtag.allocation")};
            stored->setAlignment(::llvm::Align{1u});
            if(shared) {stored->setAtomic(::llvm::AtomicOrdering::Monotonic);}
            else {stored->setMetadata(::llvm::LLVMContext::MD_tbaa,shadow_tbaa);}
            auto const fn{b.GetInsertBlock()->getParent()};
            auto const bad{::llvm::BasicBlock::Create(b.getContext(),"memtag.mismatch",fn)};
            auto const good{::llvm::BasicBlock::Create(b.getContext(),"memtag.matches",fn)};
            // Software compares the byte containing each four-bit allocation
            // tag. A masked comparison retains the loaded value for diagnostics.
            auto* const mismatch{comparison_mask==0xffu ? b.CreateICmpNE(tag,stored) :
                b.CreateICmpNE(b.CreateAnd(b.CreateXor(tag,stored),b.getInt8(comparison_mask)),b.getInt8(0u))};
            // This is layout/profile information, never a tag assumption.
            // Both successors and every diagnostic side effect remain present.
            b.CreateCondBr(mismatch,bad,good,
                ::llvm::MDBuilder{b.getContext()}.createBranchWeights(1u,2000u));
            b.SetInsertPoint(bad);
            // The common fault ABI uses the granule's starting BYTE offset,
            // matching shadow_view::check, not the shadow-array element index.
            auto* reported=stored;
            if(reload_fault_color)
            {
                // Between the branch and this report the private owner cannot
                // retag and there is no safepoint or callback. Fetch the same
                // byte on the fault edge so x86 can compare memory directly
                // on the success edge without keeping its value in a register.
                reported=b.CreateAlignedLoad(b.getInt8Ty(),address,::llvm::Align{1u},true,"memtag.fault.allocation");
            }
            fail(b.CreateZExtOrTrunc(raw,b.getInt64Ty()),b.CreateShl(b.CreateZExtOrTrunc(granule,b.getInt64Ty()),4u),
                b.CreateZExt(tag,b.getInt32Ty()),b.CreateZExt(reported,b.getInt32Ty()));
            // LLVM 23 getTerminator() requires a well-formed block and no
            // longer returns null for an unterminated block. Inspect the last
            // instruction without asking that API to assume the very property
            // being checked. This is portable to earlier LLVM providers too.
            auto const failure_block{b.GetInsertBlock()};
            if(failure_block == nullptr) { return false; }
            if(failure_block->empty() || !failure_block->back().isTerminator())
            {
                if(!deferred_fault) { return false; }
                b.CreateBr(good);
            }
            b.SetInsertPoint(good);return true;
        }};
        if(!check(first)) {return false;}
        if(needs_two_granules)
        {
            auto const fn{b.GetInsertBlock()->getParent()};
            auto const second{::llvm::BasicBlock::Create(b.getContext(),"memtag.second",fn)};
            auto const done{::llvm::BasicBlock::Create(b.getContext(),"memtag.checked",fn)};
            // Only the low nibble decides whether the last byte lies in the
            // next granule. Contained accesses still perform one shadow load.
            auto const within{b.CreateAnd(b.CreateTrunc(native_offset,b.getInt8Ty()),b.getInt8(15u))};
            auto const crosses{b.CreateICmpUGT(within,b.getInt8(16u-bytes))};
            // Keep the first comparison next to the data access in ordinary
            // private code. Unaligned accesses still check the second granule
            // before touching data; no alignment is inferred from the memarg.
            auto* weights{!shared && !deferred_fault ?
                ::llvm::MDBuilder{b.getContext()}.createBranchWeights(1u,4u) : nullptr};
            b.CreateCondBr(crosses,second,done,weights);
            b.SetInsertPoint(second);
            if(!check(b.CreateAdd(first,b.getIntN(bits,1u),"memtag.next"))) {return false;}
            b.CreateBr(done);b.SetInsertPoint(done);
        }
        return true;
    }
}
