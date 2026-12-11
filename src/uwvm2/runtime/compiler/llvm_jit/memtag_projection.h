// Copyright (c) 2026 UlteSoft. Licensed under APL-2.0 (see LICENSE).
#pragma once
#include <uwvm2/extension/memtag/instruction.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/PostOrderIterator.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/AssumptionCache.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Operator.h>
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
        if(!module.getNamedMetadata("uwvm.memtag.preserves.low60") &&
           !module.getNamedMetadata("uwvm.memtag.preserves.tag56"))
        { return; }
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
        struct preserved_tag_layout
        {
            unsigned tag_start;
            char const* property;
        };
        static constexpr preserved_tag_layout layouts[]{
            {60u, "uwvm.memtag.preserves.low60"},
            {56u, "uwvm.memtag.preserves.tag56"},
        };
        using namespace ::llvm::PatternMatch;
        auto const& dl{module.getDataLayout()};

        for(auto const [tag_start, property] : layouts)
        {
            if(!module.getNamedMetadata(property)) { continue; }
            ::std::uint64_t const high{UINT64_C(15) << tag_start};
            ::std::uint64_t const untag_mask{~high};

            auto unwrap_preserved_chain = [&](::llvm::Value* v, bool& all_aligned,
                                              ::llvm::SmallVectorImpl<::llvm::Value*>* intermediates = nullptr) -> ::llvm::Value*
            {
                for(unsigned hop{}; hop != 6u && v != nullptr; ++hop)
                {
                    if(intermediates != nullptr) { intermediates->push_back(v); }
                    if(auto* const cb{::llvm::dyn_cast<::llvm::CallBase>(v)})
                    {
                        if(auto const* const cf{cb->getCalledFunction()})
                        {
                            unsigned p_idx{UINT_MAX};
                            for(unsigned i{}, n{static_cast<unsigned>(cf->arg_size())}; i != n && i < cb->arg_size(); ++i)
                            {
                                if(cf->getAttributes().hasParamAttr(i, property)) { p_idx = i; break; }
                            }
                            if(p_idx != UINT_MAX)
                            {
                                all_aligned = all_aligned && cf->getAttributes().hasParamAttr(p_idx, "uwvm.memtag.aligned.on.return");
                                v = cb->getArgOperand(p_idx);
                                continue;
                            }
                        }
                    }
                    ::llvm::Value* oa{};
                    ::llvm::Value* ob{};
                    if(match(v, m_Or(m_Value(oa), m_Value(ob))))
                    {
                        ::llvm::Value* tmp{};
                        if(match(oa, m_c_And(m_Value(tmp), m_SpecificInt(high))))
                        { v = ob; continue; }
                        if(match(ob, m_c_And(m_Value(tmp), m_SpecificInt(high))))
                        { v = oa; continue; }
                    }
                    ::llvm::Value* inner{};
                    ::llvm::ConstantInt* m_ci{};
                    if(match(v, m_c_And(m_Value(inner), m_ConstantInt(m_ci))))
                    {
                        auto const mv{m_ci->getZExtValue()};
                        if(mv == untag_mask)
                        { v = inner; continue; }
                        if((mv | UINT64_C(0xf)) == untag_mask &&
                           (all_aligned ||
                            (::llvm::computeKnownBits(inner, dl).Zero.getZExtValue() & (untag_mask & ~mv)) == (untag_mask & ~mv)))
                        { v = inner; continue; }
                    }
                    break;
                }
                if(v != nullptr && intermediates != nullptr) { intermediates->push_back(v); }
                return v;
            };

            for(auto& bridge : module)
            {
                if(!bridge.isDeclaration() || !bridge.getReturnType()->isIntegerTy(64u)) { continue; }
                for(auto& argument : bridge.args())
                {
                    auto const index{argument.getArgNo()};
                    if(!bridge.getAttributes().hasParamAttr(index,property)) { continue; }
                    bool const aligned_ret{bridge.getAttributes().hasParamAttr(index, "uwvm.memtag.aligned.on.return")};
                    for(auto* caller : bridge.users())
                    {
                        auto* call{::llvm::dyn_cast<::llvm::CallBase>(caller)};
                        if(!call || call->getCalledFunction()!=&bridge || index>=call->arg_size() ||
                           call->getType()!=bridge.getReturnType()) { continue; }
                        auto* input{call->getArgOperand(index)};
                        bool in_aligned{aligned_ret};
                        ::llvm::SmallVector<::llvm::Value*, 8> in_roots{};
                        auto* const in_root{unwrap_preserved_chain(input, in_aligned, &in_roots)};
                        for(auto* tag_bits : ::llvm::make_early_inc_range(call->users()))
                        {
                            if(!match(tag_bits,m_c_And(m_Specific(call),m_SpecificInt(high)))) { continue; }
                            for(auto* user : ::llvm::make_early_inc_range(tag_bits->users()))
                            {
                                auto* join{::llvm::dyn_cast<::llvm::BinaryOperator>(user)};
                                if(!join || join->getOpcode() != ::llvm::Instruction::Or) { continue; }
                                ::llvm::Value* other{join->getOperand(0) == tag_bits ? join->getOperand(1) :
                                                     (join->getOperand(1) == tag_bits ? join->getOperand(0) : nullptr)};
                                if(!other) { continue; }
                                bool matched{false};
                                if((other == input || other == in_root || ::llvm::is_contained(in_roots, other)) &&
                                   (::llvm::computeKnownBits(other, dl).Zero.getZExtValue() & high) == high)
                                {
                                    matched = true;
                                }
                                else
                                {
                                    ::llvm::Value* src{};
                                    ::llvm::ConstantInt* m_ci{};
                                    if(match(other, m_c_And(m_Value(src), m_ConstantInt(m_ci))))
                                    {
                                        auto const m{m_ci->getZExtValue()};
                                        if((m & high) == 0u)
                                        {
                                            bool src_aligned{in_aligned};
                                            auto* const src_root{src == input ? in_root : unwrap_preserved_chain(src, src_aligned)};
                                            if(src == input || ::llvm::is_contained(in_roots, src) || src_root == in_root)
                                            {
                                                bool const eff_aligned{aligned_ret && src_aligned};
                                                if(m == untag_mask || (eff_aligned && (m | UINT64_C(0xf)) == untag_mask) ||
                                                   ((::llvm::computeKnownBits(src, dl).Zero.getZExtValue() & (untag_mask & ~m)) == (untag_mask & ~m)))
                                                { matched = true; }
                                            }
                                        }
                                    }
                                }
                                if(matched)
                                {
                                    join->replaceAllUsesWith(call);
                                    join->eraseFromParent();
                                    if(auto* oi{::llvm::dyn_cast<::llvm::Instruction>(other)}; oi && oi != call && oi->use_empty())
                                    { oi->eraseFromParent(); }
                                }
                            }
                            if(auto* tbi{::llvm::dyn_cast<::llvm::Instruction>(tag_bits)}; tbi && tbi->use_empty())
                            { tbi->eraseFromParent(); }
                        }
                    }
                }
            }
        }
    }

    // A bounded array index, ADM bit-recomposition or loop pointer induction
    // may modify low address bits while leaving the high tag bits unchanged.
    // Simplify tag extraction back to its dominating tag source so LLVM can
    // hoist and deduplicate tag extracts out of inner loops.
    struct memtag_projection_pass : ::llvm::PassInfoMixin<memtag_projection_pass>
    {
        ::llvm::PreservedAnalyses run(::llvm::Function& function, ::llvm::FunctionAnalysisManager& fam)
        {
            auto const& layout{function.getDataLayout()};
            ::llvm::DominatorTree const* dt{};
            bool changed{};
            for(auto& block : function) for(auto& instruction : block)
            {
                if(instruction.getOpcode() != ::llvm::Instruction::LShr ||
                   !instruction.getMetadata("uwvm.memtag.extract")) { continue; }
                auto* const shift{::llvm::dyn_cast<::llvm::ConstantInt>(instruction.getOperand(1))};
                if(!shift) { continue; }
                auto const width{shift->getBitWidth()};
                auto const start{shift->getLimitedValue()};
                if((width != 32u && width != 64u) || !start || start > width - 4u) { continue; }
                auto const low{::llvm::APInt::getLowBitsSet(width, static_cast<unsigned>(start))};
                auto const high{~low};
                // Peel one step of provably high-bit-preserving arithmetic.
                auto peel_one = [&](::llvm::Value* value) -> ::llvm::Value*
                {
                    if(auto* const bin{::llvm::dyn_cast<::llvm::BinaryOperator>(value)})
                    {
                        auto const op{bin->getOpcode()};
                        if(op == ::llvm::Instruction::Add)
                        {
                            auto const left{::llvm::computeKnownBits(bin->getOperand(0), layout).getMaxValue()};
                            auto const right{::llvm::computeKnownBits(bin->getOperand(1), layout).getMaxValue()};
                            if((left & low).ule(low - (right & low)))
                            {
                                if(right.ule(low)) { return bin->getOperand(0); }
                                if(left.ule(low)) { return bin->getOperand(1); }
                            }
                        }
                        else if(op == ::llvm::Instruction::Or)
                        {
                            if(::llvm::computeKnownBits(bin->getOperand(1), layout).getMaxValue().ule(low))
                            { return bin->getOperand(0); }
                            if(::llvm::computeKnownBits(bin->getOperand(0), layout).getMaxValue().ule(low))
                            { return bin->getOperand(1); }
                        }
                        else if(op == ::llvm::Instruction::And)
                        {
                            if(auto* const mask{::llvm::dyn_cast<::llvm::ConstantInt>(bin->getOperand(1))};
                               mask && (mask->getValue() & high) == high)
                            { return bin->getOperand(0); }
                        }
                    }
                    else if(auto* const sel{::llvm::dyn_cast<::llvm::SelectInst>(value)})
                    {
                        auto* lhs{sel->getTrueValue()};
                        auto* rhs{sel->getFalseValue()};
                        if(lhs == rhs) { return lhs; }
                        auto* l_bin{::llvm::dyn_cast<::llvm::BinaryOperator>(lhs)};
                        auto* r_bin{::llvm::dyn_cast<::llvm::BinaryOperator>(rhs)};
                        if(l_bin && l_bin->getOpcode() == ::llvm::Instruction::Add)
                        {
                            auto const a{::llvm::computeKnownBits(l_bin->getOperand(0), layout).getMaxValue()};
                            auto const b{::llvm::computeKnownBits(l_bin->getOperand(1), layout).getMaxValue()};
                            if((a & low).ule(low - (b & low)))
                            {
                                if(b.ule(low)) { lhs = l_bin->getOperand(0); }
                                else if(a.ule(low)) { lhs = l_bin->getOperand(1); }
                            }
                        }
                        if(r_bin && r_bin->getOpcode() == ::llvm::Instruction::Add)
                        {
                            auto const a{::llvm::computeKnownBits(r_bin->getOperand(0), layout).getMaxValue()};
                            auto const b{::llvm::computeKnownBits(r_bin->getOperand(1), layout).getMaxValue()};
                            if((a & low).ule(low - (b & low)))
                            {
                                if(b.ule(low)) { rhs = r_bin->getOperand(0); }
                                else if(a.ule(low)) { rhs = r_bin->getOperand(1); }
                            }
                        }
                        if(lhs == rhs) { return lhs; }
                    }
                    return nullptr;
                };
                auto* const orig{instruction.getOperand(0)};
                ::llvm::Value* cur{orig};
                for(unsigned depth{}; depth != 8u; ++depth)
                {
                    if(auto* const next{peel_one(cur)}) { cur = next; }
                    else { break; }
                }
                if(auto* const phi{::llvm::dyn_cast<::llvm::PHINode>(cur)})
                {
                    // If every incoming value of a PHI cycle preserves bits >= start
                    // and enters from one single dominating base value, the extracted
                    // tag is loop-invariant and equals that dominating base's tag.
                    ::llvm::SmallPtrSet<::llvm::PHINode const*, 8u> seen_phis{};
                    ::llvm::SmallVector<::llvm::PHINode*, 8u> work{phi};
                    seen_phis.insert(phi);
                    ::llvm::Value* root{};
                    bool valid{true};
                    while(!work.empty() && valid)
                    {
                        auto* const p{work.pop_back_val()};
                        if(p->getNumIncomingValues() == 0u || seen_phis.size() > 16u) { valid = false; break; }
                        for(unsigned i{}, n{p->getNumIncomingValues()}; i != n; ++i)
                        {
                            ::llvm::Value* v{p->getIncomingValue(i)};
                            for(unsigned depth{}; depth != 8u; ++depth)
                            {
                                if(auto* const next{peel_one(v)}) { v = next; }
                                else { break; }
                            }
                            if(auto* const next_phi{::llvm::dyn_cast<::llvm::PHINode>(v)})
                            {
                                if(seen_phis.insert(next_phi).second) { work.push_back(next_phi); }
                            }
                            else
                            {
                                if(root == nullptr) { root = v; }
                                else if(root != v) { valid = false; break; }
                            }
                        }
                    }
                    if(valid && root != nullptr)
                    {
                        if(!dt) { dt = &fam.getResult<::llvm::DominatorTreeAnalysis>(function); }
                        if(dt->dominates(root, &instruction))
                        {
                            cur = root;
                        }
                    }
                }
                if(cur != orig)
                {
                    // The discarded low bits of the base can be nonzero even
                    // when those of the derived pointer are zero.
                    instruction.setIsExact(false);
                    instruction.setOperand(0, cur);
                    changed = true;
                }
            }
            return changed ? ::llvm::PreservedAnalyses::none() : ::llvm::PreservedAnalyses::all();
        }
    };

    // 100%-sound private ADM16 reserve + activate -> claim fusion pass.
    // Performs bottom-up sink-to-activate per-slot fusion across:
    //   - SSA/pure instructions, non-volatile/non-atomic loads, software-bounded
    //     linear-data stores, outlined memtag checks,
    //   - single-entry linear continuations, cold unreachable trap guards, and
    //     acyclic 1-arm / 2-arm pre-activate diamonds,
    //   - pairwise-disjoint constant granule peer slots (`reserve`/`claim`/`activate`)
    //     on a memory with max_bytes <= 2^47 (proving zero 48-bit wrap and zero overlap).
    // Requires every use of the reservation (and any untag/retag chain) to be strictly
    // dominated by the activate site, preserving all early-return unactivated releases
    // and all use-before-activate traps.
    struct memtag_reserve_activate_fusion_pass : ::llvm::PassInfoMixin<memtag_reserve_activate_fusion_pass>
    {
        ::llvm::PreservedAnalyses run(::llvm::Function& function, ::llvm::FunctionAnalysisManager& fam)
        {
            using namespace ::llvm::PatternMatch;
            auto* const mod{function.getParent()};
            if(!mod || !mod->getNamedMetadata("uwvm.memtag.priv_reserve") || function.size() > 20480u)
            {
                return ::llvm::PreservedAnalyses::all();
            }
            auto const& f_dl{function.getDataLayout()};
            ::llvm::AssumptionCache* ac_ptr{};
            ::llvm::DominatorTree* dt_ptr{};
            auto get_ac = [&]() -> ::llvm::AssumptionCache&
            {
                if(!ac_ptr) { ac_ptr = &fam.getResult<::llvm::AssumptionAnalysis>(function); }
                return *ac_ptr;
            };
            auto get_dt = [&]() -> ::llvm::DominatorTree&
            {
                if(!dt_ptr) { dt_ptr = &fam.getResult<::llvm::DominatorTreeAnalysis>(function); }
                return *dt_ptr;
            };

            struct slot_entry
            {
                ::llvm::CallInst* call{};
                ::llvm::Function* claim_fn{};
                ::llvm::Value* owner{};
                ::llvm::Value* input{};
                ::llvm::Value* len_arg{};
                ::llvm::Value* min_arg{};
                ::std::uint64_t const_len{};
                ::std::uint64_t mem_idx{};
                ::std::uint64_t max_bytes{};
                unsigned tag_start{60u};
                bool one_granule{};
            };

            auto extract_mem_info = [](::llvm::CallInst const* ci, ::std::uint64_t& mem_idx, ::std::uint64_t& max_bytes) -> bool
            {
                auto const* md{ci->getMetadata("uwvm.memtag.priv_mem_info")};
                if(!md || md->getNumOperands() < 2u) { return false; }
                auto const* c0{::llvm::mdconst::dyn_extract_or_null<::llvm::ConstantInt>(md->getOperand(0))};
                auto const* c1{::llvm::mdconst::dyn_extract_or_null<::llvm::ConstantInt>(md->getOperand(1))};
                if(!c0 || !c1) { return false; }
                mem_idx = c0->getZExtValue();
                max_bytes = c1->getZExtValue();
                return true;
            };

            auto find_preserved_param = [](::llvm::Function const* fn, unsigned& idx_out, unsigned& tstart_out) -> bool
            {
                for(unsigned i{}, n{static_cast<unsigned>(fn->arg_size())}; i != n; ++i)
                {
                    if(fn->getAttributes().hasParamAttr(i, "uwvm.memtag.preserves.low60"))
                    {
                        idx_out = i;
                        tstart_out = 60u;
                        return true;
                    }
                    if(fn->getAttributes().hasParamAttr(i, "uwvm.memtag.preserves.tag56"))
                    {
                        idx_out = i;
                        tstart_out = 56u;
                        return true;
                    }
                }
                return false;
            };

            auto parse_slot_base = [&](::llvm::CallInst* ci, ::llvm::StringRef op_kind, slot_entry& out, unsigned& in_idx_out) -> bool
            {
                auto* const fn{ci ? ci->getCalledFunction() : nullptr};
                if(!fn || !fn->hasFnAttribute("uwvm.memtag.priv_op") ||
                   fn->getFnAttribute("uwvm.memtag.priv_op").getValueAsString() != op_kind ||
                   !fn->hasFnAttribute("uwvm.memtag.priv_granule"))
                { return false; }
                unsigned in_idx{};
                unsigned tstart{60u};
                if(!find_preserved_param(fn, in_idx, tstart) || in_idx == 0u) { return false; }
                bool const one_g{fn->getFnAttribute("uwvm.memtag.priv_granule").getValueAsString() == "1"};
                unsigned const expected_args{in_idx + (one_g ? 2u : 3u)};
                if(ci->arg_size() != expected_args) { return false; }
                ::std::uint64_t mem_i{}, max_b{};
                if(!extract_mem_info(ci, mem_i, max_b)) { return false; }
                out = slot_entry{};
                out.call = ci;
                out.owner = ci->getArgOperand(in_idx - 1u);
                out.input = ci->getArgOperand(in_idx);
                out.tag_start = tstart;
                out.one_granule = one_g;
                out.mem_idx = mem_i;
                out.max_bytes = max_b;
                if(one_g)
                {
                    out.len_arg = nullptr;
                    out.const_len = ::uwvm2::extension::memtag::granule_size;
                    out.min_arg = ci->getArgOperand(in_idx + 1u);
                }
                else
                {
                    out.len_arg = ci->getArgOperand(in_idx + 1u);
                    if(auto const* lci{::llvm::dyn_cast<::llvm::ConstantInt>(out.len_arg)}; lci && lci->getBitWidth() <= 64u)
                    { out.const_len = lci->getZExtValue(); }
                    out.min_arg = ci->getArgOperand(in_idx + 2u);
                }
                in_idx_out = in_idx;
                return true;
            };

            auto parse_reserve = [&](::llvm::CallInst* ci, slot_entry& out) -> bool
            {
                unsigned in_idx{};
                if(!parse_slot_base(ci, "reserve", out, in_idx)) { return false; }
                auto* const fn{ci->getCalledFunction()};
                if(!fn->hasFnAttribute("uwvm.memtag.claim_peer")) { return false; }
                auto* const claim_fn{mod->getFunction(fn->getFnAttribute("uwvm.memtag.claim_peer").getValueAsString())};
                if(!claim_fn || claim_fn->getFunctionType() != fn->getFunctionType()) { return false; }
                out.claim_fn = claim_fn;
                return true;
            };

            auto is_exact_mask_at = [&](::llvm::Value* inner, ::std::uint64_t m, ::std::uint64_t target,
                                        ::llvm::Instruction* mask_inst) -> bool
            {
                if(m == target) { return true; }
                if((m & ~target) != 0u || (m | UINT64_C(0xf)) != target) { return false; }
                auto* use_cxt{mask_inst};
                if(use_cxt)
                {
                    if(auto* vi{::llvm::dyn_cast<::llvm::Instruction>(inner)}; vi && !get_dt().dominates(vi, use_cxt))
                    { use_cxt = nullptr; }
                }
                auto const kb{::llvm::computeKnownBits(inner, f_dl, &get_ac(), use_cxt, &get_dt())};
                return (kb.Zero.getZExtValue() & (target & ~m)) == (target & ~m);
            };

            auto unwrap_slot_low60 = [&](::llvm::Value* v, unsigned tstart,
                                         ::llvm::SmallVectorImpl<::llvm::Value*>* intermediates = nullptr) -> ::llvm::Value*
            {
                ::std::uint64_t const high{UINT64_C(15) << tstart};
                for(unsigned hop{}; hop != 6u && v != nullptr; ++hop)
                {
                    if(intermediates != nullptr) { intermediates->push_back(v); }
                    if(auto* const ci{::llvm::dyn_cast<::llvm::CallInst>(v)})
                    {
                        auto* const fn{ci->getCalledFunction()};
                        unsigned in_idx{};
                        unsigned call_tstart{};
                        if(fn && fn->hasFnAttribute("uwvm.memtag.priv_op"))
                        {
                            auto const op{fn->getFnAttribute("uwvm.memtag.priv_op").getValueAsString()};
                            if((op == "reserve" || op == "claim" || op == "activate" || op == "release") &&
                               find_preserved_param(fn, in_idx, call_tstart) &&
                               call_tstart == tstart && in_idx < ci->arg_size())
                            {
                                v = ci->getArgOperand(in_idx);
                                continue;
                            }
                        }
                    }
                    ::llvm::Value* oa{};
                    ::llvm::Value* ob{};
                    if(match(v, m_Or(m_Value(oa), m_Value(ob))))
                    {
                        ::llvm::Value* tmp{};
                        if(match(oa, m_c_And(m_Value(tmp), m_SpecificInt(high))))
                        { v = ob; continue; }
                        if(match(ob, m_c_And(m_Value(tmp), m_SpecificInt(high))))
                        { v = oa; continue; }
                    }
                    ::llvm::Value* inner{};
                    ::llvm::ConstantInt* m_ci{};
                    if(match(v, m_c_And(m_Value(inner), m_ConstantInt(m_ci))) &&
                       is_exact_mask_at(inner, m_ci->getZExtValue(), ~high, ::llvm::dyn_cast<::llvm::Instruction>(v)))
                    {
                        v = inner;
                        continue;
                    }
                    break;
                }
                if(v != nullptr && intermediates != nullptr) { intermediates->push_back(v); }
                return v;
            };

            auto matches_reserved_ptr = [&](::llvm::Value* act_in, ::llvm::CallInst* r_ci, ::llvm::Value* r_in,
                                            unsigned tstart) -> bool
            {
                if(act_in == r_ci) { return true; }
                ::std::uint64_t const high{UINT64_C(15) << tstart};
                auto* const bo_or{::llvm::dyn_cast_or_null<::llvm::BinaryOperator>(act_in)};
                if(!bo_or || bo_or->getOpcode() != ::llvm::Instruction::Or) { return false; }
                auto check_arm = [&](::llvm::Value* hi_part, ::llvm::Value* lo_part) -> bool
                {
                    if(!match(hi_part, m_c_And(m_Specific(r_ci), m_SpecificInt(high)))) { return false; }
                    ::llvm::SmallVector<::llvm::Value*, 8> r_roots{};
                    auto* const r_root{unwrap_slot_low60(r_in, tstart, &r_roots)};
                    if(lo_part == r_in || lo_part == r_root || ::llvm::is_contained(r_roots, lo_part))
                    {
                        auto const kb{::llvm::computeKnownBits(lo_part, f_dl, &get_ac(), bo_or, &get_dt())};
                        if((kb.Zero.getZExtValue() & high) == high) { return true; }
                    }
                    ::llvm::Value* src{};
                    ::llvm::ConstantInt* m_ci{};
                    if(match(lo_part, m_c_And(m_Value(src), m_ConstantInt(m_ci))))
                    {
                        auto const mv{m_ci->getZExtValue()};
                        if((mv | UINT64_C(0xf)) == ~high &&
                           (src == r_in || ::llvm::is_contained(r_roots, src) || unwrap_slot_low60(src, tstart) == r_root))
                        { return true; }
                    }
                    return false;
                };
                return check_arm(bo_or->getOperand(0), bo_or->getOperand(1)) ||
                       check_arm(bo_or->getOperand(1), bo_or->getOperand(0));
            };

            auto parse_peer_slot = [&](::llvm::CallInst* ci, slot_entry& out) -> bool
            {
                unsigned in_idx{};
                if(parse_slot_base(ci, "reserve", out, in_idx) ||
                   parse_slot_base(ci, "claim", out, in_idx) ||
                   parse_slot_base(ci, "release", out, in_idx))
                { return true; }
                if(!parse_slot_base(ci, "activate", out, in_idx)) { return false; }
                ::llvm::Value* const act_in{out.input};
                if(auto* const r_ci{::llvm::dyn_cast<::llvm::CallInst>(act_in)})
                {
                    slot_entry r_slot{};
                    unsigned r_in_idx{};
                    if(parse_slot_base(r_ci, "reserve", r_slot, r_in_idx) ||
                       parse_slot_base(r_ci, "claim", r_slot, r_in_idx))
                    {
                        out.input = r_slot.input;
                        return true;
                    }
                    return false;
                }
                ::std::uint64_t const high{UINT64_C(15) << out.tag_start};
                if(auto* const bo_or{::llvm::dyn_cast<::llvm::BinaryOperator>(act_in)};
                   bo_or && bo_or->getOpcode() == ::llvm::Instruction::Or)
                {
                    auto try_or = [&](::llvm::Value* hi_part, ::llvm::Value* lo_part) -> bool
                    {
                        ::llvm::Value* hi_src{};
                        if(!match(hi_part, m_c_And(m_Value(hi_src), m_SpecificInt(high)))) { return false; }
                        ::llvm::Value* lo_src{};
                        ::llvm::ConstantInt* m_ci{};
                        if(match(lo_part, m_c_And(m_Value(lo_src), m_ConstantInt(m_ci))) &&
                           (m_ci->getZExtValue() | UINT64_C(0xf)) == ~high)
                        {
                            out.input = lo_src;
                            return true;
                        }
                        if((::llvm::computeKnownBits(lo_part, f_dl, &get_ac(), bo_or, &get_dt()).Zero.getZExtValue() & high) == high)
                        {
                            out.input = lo_part;
                            return true;
                        }
                        return false;
                    };
                    if(try_or(bo_or->getOperand(0), bo_or->getOperand(1)) ||
                       try_or(bo_or->getOperand(1), bo_or->getOperand(0)))
                    { return true; }
                }
                return false;
            };

            auto tbaa_name = [](::llvm::Instruction const& inst) -> ::llvm::StringRef
            {
                auto const* tag{inst.getMetadata(::llvm::LLVMContext::MD_tbaa)};
                if(!tag || tag->getNumOperands() < 2u) { return {}; }
                auto const* access{::llvm::dyn_cast_or_null<::llvm::MDNode>(tag->getOperand(1))};
                if(!access || access->getNumOperands() < 1u) { return {}; }
                if(auto const* str{::llvm::dyn_cast_or_null<::llvm::MDString>(access->getOperand(0))})
                { return str->getString(); }
                return {};
            };

            auto const& dl{function.getDataLayout()};
            auto decompose_base_off = [&](::llvm::Value* v, ::llvm::Value*& base_out, ::std::int64_t& off_out) -> bool
            {
                constexpr ::std::int64_t lim{INT64_C(1) << 39};
                ::llvm::Value* cur{v};
                ::std::int64_t total{};
                for(unsigned depth{}; depth != 3u; ++depth)
                {
                    ::llvm::Value* b{};
                    ::llvm::ConstantInt* c{};
                    if(match(cur, m_c_Add(m_Value(b), m_ConstantInt(c))) && c->getBitWidth() == 64u)
                    {
                        auto const sc{c->getSExtValue()};
                        if(sc > -lim && sc < lim && total + sc > -lim && total + sc < lim)
                        {
                            total += sc;
                            cur = b;
                            continue;
                        }
                    }
                    else if(match(cur, m_c_Or(m_Value(b), m_ConstantInt(c))) && c->getBitWidth() == 64u)
                    {
                        auto const uc{c->getZExtValue()};
                        if(uc < static_cast<::std::uint64_t>(lim))
                        {
                            auto const kb{::llvm::computeKnownBits(b, dl)};
                            if((kb.Zero.getZExtValue() & uc) == uc)
                            {
                                auto const sc{static_cast<::std::int64_t>(uc)};
                                if(total + sc > -lim && total + sc < lim)
                                {
                                    total += sc;
                                    cur = b;
                                    continue;
                                }
                            }
                        }
                    }
                    break;
                }
                base_out = cur;
                off_out = total;
                return cur != nullptr;
            };

            auto unwrap_low48_base_off = [&](auto& self, ::llvm::Value* v, ::llvm::Value*& base_out,
                                             ::std::int64_t& off_out, unsigned depth) -> bool
            {
                constexpr ::std::int64_t lim{INT64_C(1) << 39};
                constexpr ::std::uint64_t low48{0x0000ffffffffffffULL};
                constexpr ::std::uint64_t low56{0x00ffffffffffffffULL};
                ::llvm::Value* cur{v};
                ::std::int64_t total{};
                for(unsigned hop{}; hop != 16u && cur != nullptr; ++hop)
                {
                    ::llvm::Value* b{};
                    ::std::int64_t step_off{};
                    if(decompose_base_off(cur, b, step_off) && b != cur &&
                       total + step_off > -lim && total + step_off < lim)
                    {
                        total += step_off;
                        cur = b;
                        continue;
                    }
                    if(auto* const ci{::llvm::dyn_cast<::llvm::CallInst>(cur)})
                    {
                        auto* const fn{ci->getCalledFunction()};
                        unsigned in_idx{};
                        unsigned call_tstart{};
                        if(fn && fn->hasFnAttribute("uwvm.memtag.priv_op"))
                        {
                            auto const op{fn->getFnAttribute("uwvm.memtag.priv_op").getValueAsString()};
                            if((op == "reserve" || op == "claim" || op == "activate" || op == "release") &&
                               find_preserved_param(fn, in_idx, call_tstart) && in_idx < ci->arg_size())
                            {
                                cur = ci->getArgOperand(in_idx);
                                continue;
                            }
                        }
                    }
                    if(auto* const bo_or{::llvm::dyn_cast<::llvm::BinaryOperator>(cur)};
                       bo_or && bo_or->getOpcode() == ::llvm::Instruction::Or)
                    {
                        auto try_unwrap_or = [&](::llvm::Value* hi_part, ::llvm::Value* lo_part) -> ::llvm::Value*
                        {
                            for(::std::uint64_t const high : {UINT64_C(0xf000000000000000), UINT64_C(0x0f00000000000000)})
                            {
                                ::llvm::Value* hi_v{};
                                if(!match(hi_part, m_c_And(m_Value(hi_v), m_SpecificInt(high)))) { continue; }
                                ::llvm::Value* lo_v{};
                                ::llvm::ConstantInt* mv_ci{};
                                if(match(lo_part, m_c_And(m_Value(lo_v), m_ConstantInt(mv_ci))))
                                {
                                    auto const mv{mv_ci->getZExtValue()};
                                    auto* const lo_inst{::llvm::dyn_cast<::llvm::Instruction>(lo_part)};
                                    if(is_exact_mask_at(lo_v, mv, ~high, lo_inst) ||
                                       is_exact_mask_at(lo_v, mv, low56, lo_inst) ||
                                       is_exact_mask_at(lo_v, mv, low48, lo_inst))
                                    { return lo_v; }
                                }
                                if((::llvm::computeKnownBits(lo_part, f_dl, &get_ac(), bo_or, &get_dt()).Zero.getZExtValue() & high) == high)
                                { return lo_part; }
                            }
                            return nullptr;
                        };
                        if(auto* nxt{try_unwrap_or(bo_or->getOperand(0), bo_or->getOperand(1))})
                        { cur = nxt; continue; }
                        if(auto* nxt{try_unwrap_or(bo_or->getOperand(1), bo_or->getOperand(0))})
                        { cur = nxt; continue; }
                    }
                    ::llvm::Value* inner{};
                    ::llvm::ConstantInt* mv_ci{};
                    if(match(cur, m_c_And(m_Value(inner), m_ConstantInt(mv_ci))))
                    {
                        auto const mv{mv_ci->getZExtValue()};
                        auto* const cur_inst{::llvm::dyn_cast<::llvm::Instruction>(cur)};
                        if(is_exact_mask_at(inner, mv, low48, cur_inst) ||
                           is_exact_mask_at(inner, mv, low56, cur_inst) ||
                           is_exact_mask_at(inner, mv, ~UINT64_C(0xf000000000000000), cur_inst) ||
                           is_exact_mask_at(inner, mv, ~UINT64_C(0x0f00000000000000), cur_inst))
                        {
                            cur = inner;
                            continue;
                        }
                    }
                    break;
                }
                if(!cur) { return false; }
                if(auto* const phi{::llvm::dyn_cast<::llvm::PHINode>(cur)})
                {
                    unsigned const nv{phi->getNumIncomingValues()};
                    if(depth >= 2u || nv == 0u || nv > 8u) { return false; }
                    ::llvm::Value* b0{};
                    ::std::int64_t o0{};
                    if(!self(self, phi->getIncomingValue(0u), b0, o0, depth + 1u)) { return false; }
                    for(unsigned i{1u}; i != nv; ++i)
                    {
                        ::llvm::Value* bi{};
                        ::std::int64_t oi{};
                        if(!self(self, phi->getIncomingValue(i), bi, oi, depth + 1u) || bi != b0 || oi != o0)
                        { return false; }
                    }
                    if(o0 <= -lim || o0 >= lim || total + o0 <= -lim || total + o0 >= lim) { return false; }
                    base_out = b0;
                    off_out = total + o0;
                    return true;
                }
                if(auto const* c_in{::llvm::dyn_cast<::llvm::ConstantInt>(cur)}; c_in && c_in->getBitWidth() == 64u)
                {
                    auto const uv{c_in->getZExtValue()};
                    if(uv >= (UINT64_C(1) << 47)) { return false; }
                    base_out = ::llvm::ConstantInt::get(c_in->getType(), 0u);
                    auto const suv{static_cast<::std::int64_t>(uv)};
                    if(suv > (INT64_C(1) << 46) - total) { return false; }
                    off_out = total + suv;
                    return true;
                }
                base_out = cur;
                off_out = total;
                return true;
            };

            auto decompose_slot_interval = [&](slot_entry const& s, ::llvm::Value*& base_out, ::std::int64_t& lo_out, ::std::int64_t& hi_out) -> bool
            {
                if(s.const_len == 0u || s.const_len > (UINT64_C(1) << 30) ||
                   (s.const_len & (::uwvm2::extension::memtag::granule_size - 1u)) != 0u ||
                   (!::llvm::isa<::llvm::Instruction>(s.input) &&
                    !::llvm::isa<::llvm::Argument>(s.input) &&
                    !::llvm::isa<::llvm::ConstantInt>(s.input)))
                { return false; }
                ::llvm::Value* base_v{};
                ::std::int64_t off_v{};
                if(!unwrap_low48_base_off(unwrap_low48_base_off, s.input, base_v, off_v, 0u))
                { return false; }
                if((static_cast<::std::uint64_t>(off_v) & (::uwvm2::extension::memtag::granule_size - 1u)) != 0u)
                { return false; }
                base_out = base_v;
                lo_out = off_v;
                hi_out = off_v + static_cast<::std::int64_t>(s.const_len);
                return true;
            };

            auto unwrap_owner = [](::llvm::Value* v) noexcept -> ::llvm::Value*
            {
                for(unsigned depth{}; depth < 4u && v; ++depth)
                {
                    if(auto* const ce{::llvm::dyn_cast<::llvm::ConstantExpr>(v)})
                    {
                        auto const opc{ce->getOpcode()};
                        if((opc == ::llvm::Instruction::PtrToInt || opc == ::llvm::Instruction::ZExt) &&
                           ce->getNumOperands() >= 1u)
                        {
                            v = ce->getOperand(0u);
                            continue;
                        }
                    }
                    if(auto* const p2i{::llvm::dyn_cast<::llvm::PtrToIntInst>(v)})
                    {
                        v = p2i->getOperand(0u);
                        continue;
                    }
                    if(auto* const zext{::llvm::dyn_cast<::llvm::ZExtInst>(v)})
                    {
                        v = zext->getOperand(0u);
                        continue;
                    }
                    if(auto* const ld{::llvm::dyn_cast<::llvm::LoadInst>(v)})
                    {
                        if(!ld->isVolatile())
                        {
                            if(auto* const gv{::llvm::dyn_cast<::llvm::GlobalValue>(ld->getPointerOperand())})
                            {
                                v = gv;
                                continue;
                            }
                        }
                    }
                    break;
                }
                return v;
            };

            auto same_owner = [&](::llvm::Value* a, ::llvm::Value* b) noexcept -> bool
            {
                if(a == b) { return true; }
                if(!a || !b) { return false; }
                return unwrap_owner(a) == unwrap_owner(b);
            };

            auto is_assume_inst = [](::llvm::Value* v) noexcept -> ::llvm::Instruction*
            {
                if(auto* const ii{::llvm::dyn_cast_or_null<::llvm::IntrinsicInst>(v)})
                {
                    if(ii->getIntrinsicID() == ::llvm::Intrinsic::assume) { return ii; }
                }
                return nullptr;
            };

            auto collect_align_assume_chain = [&](::llvm::User* u, ::llvm::SmallVectorImpl<::llvm::Instruction*>& out) -> bool
            {
                if(!u) { return false; }
                if(auto* const ass{is_assume_inst(u)})
                {
                    if(!::llvm::is_contained(out, ass)) { out.push_back(ass); }
                    return true;
                }
                auto match_cmp_assume = [&](::llvm::ICmpInst* cmp, ::llvm::Instruction* op1, ::llvm::Instruction* op2) -> bool
                {
                    if(!cmp || !cmp->hasOneUse()) { return false; }
                    auto* const ass{is_assume_inst(*cmp->user_begin())};
                    if(!ass) { return false; }
                    auto push_unique = [&](::llvm::Instruction* inst)
                    {
                        if(inst && !::llvm::is_contained(out, inst)) { out.push_back(inst); }
                    };
                    push_unique(ass);
                    push_unique(cmp);
                    push_unique(op1);
                    push_unique(op2);
                    return true;
                };
                if(auto* const cmp{::llvm::dyn_cast<::llvm::ICmpInst>(u)})
                {
                    return match_cmp_assume(cmp, nullptr, nullptr);
                }
                if(auto* const bin{::llvm::dyn_cast<::llvm::BinaryOperator>(u)})
                {
                    if(bin->getOpcode() == ::llvm::Instruction::And && bin->hasOneUse())
                    {
                        return match_cmp_assume(::llvm::dyn_cast<::llvm::ICmpInst>(*bin->user_begin()), bin, nullptr);
                    }
                }
                if(auto* const tr{::llvm::dyn_cast<::llvm::TruncInst>(u)})
                {
                    auto* const ty{tr->getType()};
                    if(ty && ty->isIntegerTy() && ty->getIntegerBitWidth() <= 16u && tr->hasOneUse())
                    {
                        auto* const tu{*tr->user_begin()};
                        if(auto* const cmp{::llvm::dyn_cast<::llvm::ICmpInst>(tu)})
                        {
                            return match_cmp_assume(cmp, tr, nullptr);
                        }
                        if(auto* const bin{::llvm::dyn_cast<::llvm::BinaryOperator>(tu)})
                        {
                            if(bin->getOpcode() == ::llvm::Instruction::And && bin->hasOneUse())
                            {
                                return match_cmp_assume(::llvm::dyn_cast<::llvm::ICmpInst>(*bin->user_begin()), bin, tr);
                            }
                        }
                    }
                }
                return false;
            };

            auto are_proven_disjoint = [&](slot_entry const& a, slot_entry const& b) -> bool
            {
                if(a.mem_idx != b.mem_idx || !same_owner(a.owner, b.owner) ||
                   a.max_bytes == 0u || a.max_bytes > (UINT64_C(1) << 48))
                { return false; }
                ::llvm::Value* base_a{};
                ::llvm::Value* base_b{};
                ::std::int64_t lo_a{}, hi_a{}, lo_b{}, hi_b{};
                if(!decompose_slot_interval(a, base_a, lo_a, hi_a) ||
                   !decompose_slot_interval(b, base_b, lo_b, hi_b) ||
                   base_a != base_b)
                { return false; }
                auto const min_lo{lo_a < lo_b ? lo_a : lo_b};
                auto const max_hi{hi_a > hi_b ? hi_a : hi_b};
                if(max_hi - min_lo > (INT64_C(1) << 46)) { return false; }
                return hi_a <= lo_b || hi_b <= lo_a;
            };

            auto find_unique_activate = [&](slot_entry const& r, ::llvm::CallInst*& act_out,
                                            ::llvm::BinaryOperator*& and_out, ::llvm::BinaryOperator*& or_out) -> bool
            {
                auto* const r_ci{r.call};
                act_out = nullptr;
                and_out = nullptr;
                or_out = nullptr;
                auto try_act = [&](::llvm::CallInst* ci, ::llvm::BinaryOperator* a_op, ::llvm::BinaryOperator* o_op) -> bool
                {
                    slot_entry a_slot{};
                    unsigned in_idx{};
                    if(!parse_slot_base(ci, "activate", a_slot, in_idx)) { return true; }
                    if(a_slot.one_granule != r.one_granule || a_slot.mem_idx != r.mem_idx ||
                       a_slot.tag_start != r.tag_start ||
                       !same_owner(a_slot.owner, r.owner) || a_slot.min_arg != r.min_arg ||
                       (!r.one_granule && a_slot.len_arg != r.len_arg))
                    { return false; }
                    if(!matches_reserved_ptr(a_slot.input, r_ci, r.input, r.tag_start)) { return false; }
                    if(act_out != nullptr) { return false; }
                    act_out = ci;
                    and_out = a_op;
                    or_out = o_op;
                    return true;
                };
                for(auto* user : r_ci->users())
                {
                    if(auto* const ci{::llvm::dyn_cast<::llvm::CallInst>(user)})
                    {
                        if(!try_act(ci, nullptr, nullptr)) { return false; }
                    }
                    else if(auto* const bo{::llvm::dyn_cast<::llvm::BinaryOperator>(user)};
                            bo && bo->getOpcode() == ::llvm::Instruction::And)
                    {
                        for(auto* bu : bo->users())
                        {
                            if(auto* const oo{::llvm::dyn_cast<::llvm::BinaryOperator>(bu)};
                               oo && oo->getOpcode() == ::llvm::Instruction::Or)
                            {
                                for(auto* ou : oo->users())
                                {
                                    if(auto* const ci{::llvm::dyn_cast<::llvm::CallInst>(ou)})
                                    {
                                        if(!try_act(ci, bo, oo)) { return false; }
                                    }
                                }
                            }
                        }
                    }
                }
                return act_out != nullptr;
            };

            auto is_pure_cold_trap_block = [&](::llvm::BasicBlock const* tb, ::llvm::BasicBlock const* forbidden) -> bool
            {
                if(!tb || tb == forbidden || tb->size() > 16u) { return false; }
                auto const* term{tb->getTerminator()};
                if(!term || !::llvm::isa<::llvm::UnreachableInst>(term)) { return false; }
                for(auto const& inst : *tb)
                {
                    if(&inst == term) { break; }
                    if(::llvm::isa<::llvm::StoreInst>(&inst) || ::llvm::isa<::llvm::AtomicRMWInst>(&inst) ||
                       ::llvm::isa<::llvm::AtomicCmpXchgInst>(&inst))
                    { return false; }
                }
                return true;
            };

            ::llvm::SmallVector<::llvm::CallInst*, 32> reserve_calls{};
            for(auto& bb : function)
            {
                for(auto& inst : bb)
                {
                    if(auto* const ci{::llvm::dyn_cast<::llvm::CallInst>(&inst)})
                    {
                        slot_entry tmp{};
                        if(parse_reserve(ci, tmp)) { reserve_calls.push_back(ci); }
                    }
                }
            }

            bool changed{};
            for(::std::size_t ri{reserve_calls.size()}; ri != 0u;)
            {
                --ri;
                auto* const r_ci{reserve_calls[ri]};
                if(!r_ci || !r_ci->getParent()) { continue; }
                slot_entry r_slot{};
                if(!parse_reserve(r_ci, r_slot)) { continue; }

                auto try_elide_epilogue_rel_res_rel = [&]() -> bool
                {
                    ::std::uint64_t const high{UINT64_C(15) << r_slot.tag_start};
                    ::llvm::CallInst* rel1_ci{::llvm::dyn_cast<::llvm::CallInst>(r_slot.input)};
                    ::llvm::BinaryOperator* rel1_and{};
                    ::llvm::BinaryOperator* rel1_or{};
                    slot_entry rel1_slot{};
                    unsigned rel1_in_idx{};
                    if(rel1_ci)
                    {
                        if(!parse_slot_base(rel1_ci, "release", rel1_slot, rel1_in_idx)) { return false; }
                    }
                    else if(auto* const or1{::llvm::dyn_cast<::llvm::BinaryOperator>(r_slot.input)};
                            or1 && or1->getOpcode() == ::llvm::Instruction::Or)
                    {
                        auto match_rel1 = [&](::llvm::Value* hi_part) -> ::llvm::CallInst*
                        {
                            ::llvm::Value* cand_v{};
                            if(!match(hi_part, m_c_And(m_Value(cand_v), m_SpecificInt(high)))) { return nullptr; }
                            auto* const ci{::llvm::dyn_cast<::llvm::CallInst>(cand_v)};
                            slot_entry cand_slot{};
                            unsigned cand_in_idx{};
                            if(!ci || !parse_slot_base(ci, "release", cand_slot, cand_in_idx)) { return nullptr; }
                            if(!matches_reserved_ptr(or1, ci, cand_slot.input, cand_slot.tag_start)) { return nullptr; }
                            rel1_slot = cand_slot;
                            rel1_in_idx = cand_in_idx;
                            rel1_and = ::llvm::cast<::llvm::BinaryOperator>(hi_part);
                            rel1_or = or1;
                            return ci;
                        };
                        rel1_ci = match_rel1(or1->getOperand(0));
                        if(!rel1_ci) { rel1_ci = match_rel1(or1->getOperand(1)); }
                    }
                    if(!rel1_ci || rel1_ci == r_ci || rel1_ci->getParent() != r_ci->getParent())
                    { return false; }
                    if(rel1_slot.one_granule != r_slot.one_granule || rel1_slot.mem_idx != r_slot.mem_idx ||
                       rel1_slot.tag_start != r_slot.tag_start ||
                       !same_owner(rel1_slot.owner, r_slot.owner) || rel1_slot.min_arg != r_slot.min_arg ||
                       (!r_slot.one_granule && rel1_slot.len_arg != r_slot.len_arg))
                    { return false; }

                    auto can_cross_rel_res = [&](::llvm::Instruction const& inst) -> bool
                    {
                        if(::llvm::isa<::llvm::PHINode>(&inst)) { return true; }
                        if(auto const* intr{::llvm::dyn_cast<::llvm::IntrinsicInst>(&inst)})
                        {
                            if(::llvm::isa<::llvm::AssumeInst>(intr) || intr->isLifetimeStartOrEnd()) { return true; }
                        }
                        if(auto const* ci{::llvm::dyn_cast<::llvm::CallInst>(&inst)})
                        {
                            slot_entry peer{};
                            return parse_peer_slot(const_cast<::llvm::CallInst*>(ci), peer) &&
                                   are_proven_disjoint(r_slot, peer);
                        }
                        if(::llvm::isa<::llvm::CallBase>(&inst) || inst.isTerminator() ||
                           inst.mayReadOrWriteMemory() || inst.mayHaveSideEffects())
                        { return false; }
                        return true;
                    };

                    for(auto it_b{::std::next(rel1_ci->getIterator())}; it_b != r_ci->getIterator(); ++it_b)
                    {
                        if(it_b == r_ci->getParent()->end() || !can_cross_rel_res(*it_b)) { return false; }
                    }

                    ::llvm::CallInst* rel2_ci{};
                    ::llvm::BinaryOperator* r_ep_and{};
                    ::llvm::BinaryOperator* r_ep_or{};
                    ::llvm::SmallVector<::llvm::Instruction*, 12> dead_assumes{};
                    for(auto* const u : r_ci->users())
                    {
                        if(collect_align_assume_chain(u, dead_assumes)) { continue; }
                        if(auto* const cand_ci{::llvm::dyn_cast<::llvm::CallInst>(u)})
                        {
                            if(rel2_ci || r_ep_and || r_ep_or) { return false; }
                            rel2_ci = cand_ci;
                            continue;
                        }
                        if(auto* const bo_and{::llvm::dyn_cast<::llvm::BinaryOperator>(u)};
                           bo_and && match(bo_and, m_c_And(m_Specific(r_ci), m_SpecificInt(high))))
                        {
                            if(rel2_ci || r_ep_and || r_ep_or || !bo_and->hasOneUse()) { return false; }
                            auto* const bo_or{::llvm::dyn_cast<::llvm::BinaryOperator>(*bo_and->user_begin())};
                            if(!bo_or || bo_or->getOpcode() != ::llvm::Instruction::Or) { return false; }
                            r_ep_and = bo_and;
                            r_ep_or = bo_or;
                            for(auto* const ou : bo_or->users())
                            {
                                if(collect_align_assume_chain(ou, dead_assumes)) { continue; }
                                auto* const cand_ci{::llvm::dyn_cast<::llvm::CallInst>(ou)};
                                if(!cand_ci || rel2_ci != nullptr) { return false; }
                                rel2_ci = cand_ci;
                            }
                            continue;
                        }
                        return false;
                    }
                    if(!rel2_ci || rel2_ci == r_ci || rel2_ci == rel1_ci || rel2_ci->getParent() == nullptr)
                    { return false; }
                    slot_entry rel2_slot{};
                    unsigned rel2_in_idx{};
                    if(!parse_slot_base(rel2_ci, "release", rel2_slot, rel2_in_idx)) { return false; }
                    if(r_ep_or)
                    {
                        if(rel2_slot.input != r_ep_or || !matches_reserved_ptr(r_ep_or, r_ci, r_slot.input, r_slot.tag_start))
                        { return false; }
                    }
                    else if(rel2_slot.input != r_ci) { return false; }
                    if(rel2_slot.one_granule != r_slot.one_granule || rel2_slot.mem_idx != r_slot.mem_idx ||
                       rel2_slot.tag_start != r_slot.tag_start ||
                       !same_owner(rel2_slot.owner, r_slot.owner) || rel2_slot.min_arg != r_slot.min_arg ||
                       (!r_slot.one_granule && rel2_slot.len_arg != r_slot.len_arg))
                    { return false; }

                    ::llvm::SmallPtrSet<::llvm::BasicBlock const*, 8> visited{};
                    auto* cur{r_ci->getParent()};
                    auto it_f{::std::next(r_ci->getIterator())};
                    unsigned hops{}, steps{};
                    bool found_rel2{false};
                    visited.insert(cur);
                    while(true)
                    {
                        if(++hops > 8u) { break; }
                        auto* const term{cur->getTerminator()};
                        bool fail{false};
                        for(; it_f != cur->end() && &*it_f != term; ++it_f)
                        {
                            if(&*it_f == rel2_ci)
                            {
                                found_rel2 = true;
                                break;
                            }
                            if(++steps > 256u || !can_cross_rel_res(*it_f))
                            {
                                fail = true;
                                break;
                            }
                        }
                        if(found_rel2 || fail) { break; }
                        auto const* br{::llvm::dyn_cast<::llvm::BranchInst>(term)};
                        if(!br || !br->isUnconditional()) { break; }
                        auto* const dst{br->getSuccessor(0)};
                        if(!dst || dst->getSinglePredecessor() != cur || !visited.insert(dst).second) { break; }
                        cur = dst;
                        it_f = cur->begin();
                    }
                    if(!found_rel2) { return false; }

                    rel2_ci->replaceAllUsesWith(rel1_ci);
                    rel2_ci->eraseFromParent();
                    for(auto* const inst : dead_assumes)
                    {
                        if(inst && inst->use_empty()) { inst->eraseFromParent(); }
                    }
                    if(r_ep_or && r_ep_or->use_empty())
                    {
                        ::llvm::Value* o0{r_ep_or->getOperand(0)};
                        ::llvm::Value* o1{r_ep_or->getOperand(1)};
                        r_ep_or->eraseFromParent();
                        if(auto* i0{::llvm::dyn_cast<::llvm::Instruction>(o0)}; i0 && i0 != r_ep_and && i0->use_empty())
                        { i0->eraseFromParent(); }
                        if(auto* i1{::llvm::dyn_cast<::llvm::Instruction>(o1)}; i1 && i1 != r_ep_and && i1->use_empty())
                        { i1->eraseFromParent(); }
                    }
                    if(r_ep_and && r_ep_and->use_empty()) { r_ep_and->eraseFromParent(); }
                    if(!r_ci->use_empty()) { r_ci->replaceAllUsesWith(rel1_ci); }
                    if(r_ci->use_empty()) { r_ci->eraseFromParent(); }
                    if(rel1_or)
                    {
                        ::llvm::SmallVector<::llvm::Instruction*, 8> rel1_assumes{};
                        bool only_assumes{true};
                        for(auto* const u : rel1_or->users())
                        {
                            if(!collect_align_assume_chain(u, rel1_assumes)) { only_assumes = false; break; }
                        }
                        if(only_assumes)
                        {
                            for(auto* const inst : rel1_assumes)
                            {
                                if(inst && inst->use_empty()) { inst->eraseFromParent(); }
                            }
                            if(rel1_or->use_empty())
                            {
                                ::llvm::Value* o0{rel1_or->getOperand(0)};
                                ::llvm::Value* o1{rel1_or->getOperand(1)};
                                rel1_or->eraseFromParent();
                                if(auto* i0{::llvm::dyn_cast<::llvm::Instruction>(o0)}; i0 && i0 != rel1_and && i0->use_empty())
                                { i0->eraseFromParent(); }
                                if(auto* i1{::llvm::dyn_cast<::llvm::Instruction>(o1)}; i1 && i1 != rel1_and && i1->use_empty())
                                { i1->eraseFromParent(); }
                            }
                            if(rel1_and && rel1_and->use_empty()) { rel1_and->eraseFromParent(); }
                        }
                    }
                    return true;
                };

                ::llvm::CallInst* a_ci{};
                ::llvm::BinaryOperator* and_op{};
                ::llvm::BinaryOperator* or_op{};
                if(!find_unique_activate(r_slot, a_ci, and_op, or_op))
                {
                    if(try_elide_epilogue_rel_res_rel()) { changed = true; }
                    continue;
                }
                if(a_ci == r_ci || a_ci->getParent() == nullptr) { continue; }

                auto can_cross_inst = [&](::llvm::Instruction const& inst) -> bool
                {
                    if(::llvm::isa<::llvm::PHINode>(&inst)) { return true; }
                    if(auto const* intr{::llvm::dyn_cast<::llvm::IntrinsicInst>(&inst)})
                    {
                        if(::llvm::isa<::llvm::AssumeInst>(intr) || intr->isLifetimeStartOrEnd()) { return true; }
                    }
                    if(auto const* li{::llvm::dyn_cast<::llvm::LoadInst>(&inst)})
                    { return !li->isVolatile() && !li->isAtomic(); }
                    if(auto const* si{::llvm::dyn_cast<::llvm::StoreInst>(&inst)})
                    { return !si->isVolatile() && !si->isAtomic() && tbaa_name(*si) == "uwvm.tbaa.linear_data"; }
                    if(auto const* ci{::llvm::dyn_cast<::llvm::CallInst>(&inst)})
                    {
                        auto const* callee{ci->getCalledFunction()};
                        if(callee && (callee->hasFnAttribute("uwvm.memtag.outlined_chk1") ||
                                      callee->hasFnAttribute("uwvm.memtag.outlined_chk2")))
                        { return true; }
                        slot_entry peer{};
                        return parse_peer_slot(const_cast<::llvm::CallInst*>(ci), peer) &&
                               are_proven_disjoint(r_slot, peer);
                    }
                    if(::llvm::isa<::llvm::CallBase>(&inst) || inst.isTerminator() ||
                       inst.mayReadOrWriteMemory() || inst.mayHaveSideEffects())
                    { return false; }
                    return true;
                };

                ::llvm::SmallPtrSet<::llvm::BasicBlock const*, 32> pre_blocks{};
                auto* const r_bb{r_ci->getParent()};
                auto* const a_bb{a_ci->getParent()};
                if(r_bb != a_bb) { pre_blocks.insert(r_bb); }

                ::llvm::BasicBlock* cur_bb{r_bb};
                ::llvm::BasicBlock::iterator cur_it{::std::next(r_ci->getIterator())};
                unsigned steps_blocks{};
                unsigned steps_insts{};
                bool reached{false};

                auto walk_arm_to_merge = [&](::llvm::BasicBlock* arm_bb, ::llvm::BasicBlock* merge_bb,
                                             ::llvm::SmallVectorImpl<::llvm::BasicBlock*>& arm_blocks) -> bool
                {
                    ::llvm::BasicBlock* w{arm_bb};
                    for(unsigned hops{}; hops != 4u; ++hops)
                    {
                        if(!w || w == r_bb || w == a_bb || w == merge_bb || pre_blocks.contains(w))
                        { return false; }
                        for(auto const* ab : arm_blocks)
                        {
                            if(ab == w) { return false; }
                        }
                        if(!arm_blocks.empty() && w->getSinglePredecessor() == nullptr)
                        { return false; }
                        if(hops == 0u && w->getSinglePredecessor() != cur_bb) { return false; }
                        auto const* w_term{w->getTerminator()};
                        for(auto const& inst : *w)
                        {
                            if(&inst == w_term) { break; }
                            if(++steps_insts > 2048u || !can_cross_inst(inst)) { return false; }
                        }
                        arm_blocks.push_back(w);
                        if(auto const* br{::llvm::dyn_cast<::llvm::BranchInst>(w_term)})
                        {
                            if(br->isUnconditional())
                            {
                                auto* const dst{br->getSuccessor(0)};
                                if(dst == merge_bb) { return true; }
                                if(dst->getSinglePredecessor() != w) { return false; }
                                w = dst;
                                continue;
                            }
                            auto* const s0{br->getSuccessor(0)};
                            auto* const s1{br->getSuccessor(1)};
                            if(is_pure_cold_trap_block(s1, a_bb) && s1 != merge_bb && !pre_blocks.contains(s1))
                            {
                                arm_blocks.push_back(s1);
                                if(s0 == merge_bb) { return true; }
                                if(s0->getSinglePredecessor() != w) { return false; }
                                w = s0;
                                continue;
                            }
                            if(is_pure_cold_trap_block(s0, a_bb) && s0 != merge_bb && !pre_blocks.contains(s0))
                            {
                                arm_blocks.push_back(s0);
                                if(s1 == merge_bb) { return true; }
                                if(s1->getSinglePredecessor() != w) { return false; }
                                w = s1;
                                continue;
                            }
                        }
                        return false;
                    }
                    return false;
                };

                while(true)
                {
                    if(++steps_blocks > 96u) { break; }
                    auto* const term{cur_bb->getTerminator()};
                    bool fail_block{false};
                    for(; cur_it != cur_bb->end() && &*cur_it != term; ++cur_it)
                    {
                        if(cur_bb == a_bb && &*cur_it == a_ci)
                        {
                            reached = true;
                            break;
                        }
                        if(++steps_insts > 2048u || !can_cross_inst(*cur_it))
                        {
                            fail_block = true;
                            break;
                        }
                    }
                    if(reached || fail_block) { break; }
                    if(cur_bb == a_bb) { break; }

                    auto const* br{::llvm::dyn_cast<::llvm::BranchInst>(term)};
                    if(!br) { break; }
                    ::llvm::BasicBlock* next_bb{};
                    if(br->isUnconditional())
                    {
                        auto* const dst{br->getSuccessor(0)};
                        if(dst && dst->getSinglePredecessor() == cur_bb && !pre_blocks.contains(dst))
                        { next_bb = dst; }
                    }
                    else
                    {
                        auto* const s0{br->getSuccessor(0)};
                        auto* const s1{br->getSuccessor(1)};
                        if(is_pure_cold_trap_block(s1, a_bb) && s0 != s1 &&
                           s0->getSinglePredecessor() == cur_bb && !pre_blocks.contains(s0) && !pre_blocks.contains(s1))
                        {
                            pre_blocks.insert(s1);
                            next_bb = s0;
                        }
                        else if(is_pure_cold_trap_block(s0, a_bb) && s0 != s1 &&
                                s1->getSinglePredecessor() == cur_bb && !pre_blocks.contains(s1) && !pre_blocks.contains(s0))
                        {
                            pre_blocks.insert(s0);
                            next_bb = s1;
                        }
                        else
                        {
                            // Acyclic 1-arm diamond: cur_bb -> arm -> merge_bb and cur_bb -> merge_bb.
                            ::llvm::SmallVector<::llvm::BasicBlock*, 8> arm_blocks{};
                            if(s0 != s1 && s1->hasNPredecessors(2u) && !pre_blocks.contains(s1) &&
                               walk_arm_to_merge(s0, s1, arm_blocks))
                            {
                                for(auto* ab : arm_blocks) { pre_blocks.insert(ab); }
                                next_bb = s1;
                            }
                            else
                            {
                                arm_blocks.clear();
                                if(s0 != s1 && s0->hasNPredecessors(2u) && !pre_blocks.contains(s0) &&
                                   walk_arm_to_merge(s1, s0, arm_blocks))
                                {
                                    for(auto* ab : arm_blocks) { pre_blocks.insert(ab); }
                                    next_bb = s0;
                                }
                                else if(s0 != s1 && s0 != a_bb && s1 != a_bb)
                                {
                                    // Symmetric 2-arm diamond: cur_bb -> {s0, s1} -> same merge_bb.
                                    auto find_uncond_dst = [](::llvm::BasicBlock* b) -> ::llvm::BasicBlock*
                                    {
                                        if(auto const* tb{::llvm::dyn_cast<::llvm::BranchInst>(b->getTerminator())};
                                           tb && tb->isUnconditional())
                                        { return tb->getSuccessor(0); }
                                        return nullptr;
                                    };
                                    auto* const m0{find_uncond_dst(s0)};
                                    ::llvm::SmallVector<::llvm::BasicBlock*, 8> left_blocks{}, right_blocks{};
                                    if(m0 && m0 != cur_bb && m0 != s0 && m0 != s1 &&
                                       m0->hasNPredecessors(2u) && !pre_blocks.contains(m0) &&
                                       walk_arm_to_merge(s0, m0, left_blocks) &&
                                       walk_arm_to_merge(s1, m0, right_blocks))
                                    {
                                        bool overlap_arm{false};
                                        for(auto* lb : left_blocks)
                                        {
                                            for(auto* rb : right_blocks)
                                            {
                                                if(lb == rb) { overlap_arm = true; break; }
                                            }
                                            if(overlap_arm) { break; }
                                        }
                                        if(!overlap_arm)
                                        {
                                            for(auto* lb : left_blocks) { pre_blocks.insert(lb); }
                                            for(auto* rb : right_blocks) { pre_blocks.insert(rb); }
                                            next_bb = m0;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if(!next_bb) { break; }
                    if(next_bb != a_bb) { pre_blocks.insert(next_bb); }
                    cur_bb = next_bb;
                    cur_it = cur_bb->begin();
                }

                if(!reached) { continue; }

                // Every remaining use of r_ci, and_op, and or_op must execute strictly after a_ci.
                ::llvm::SmallVector<::llvm::Instruction*, 12> dead_assumes{};
                auto check_post_activate_user = [&](::llvm::Instruction* ui, ::llvm::Value* def_val) -> bool
                {
                    if(!ui) { return false; }
                    auto* const ubb{ui->getParent()};
                    if(!ubb || (ubb != a_bb && pre_blocks.contains(ubb))) { return false; }
                    if(auto* const phi{::llvm::dyn_cast<::llvm::PHINode>(ui)})
                    {
                        if(ubb == a_bb) { return false; }
                        for(unsigned pi{}, pn{phi->getNumIncomingValues()}; pi != pn; ++pi)
                        {
                            if(phi->getIncomingValue(pi) == def_val)
                            {
                                auto* const ib{phi->getIncomingBlock(pi)};
                                if(ib == a_bb)
                                {
                                    if(!a_ci->comesBefore(ib->getTerminator())) { return false; }
                                }
                                else if(pre_blocks.contains(ib))
                                {
                                    return false;
                                }
                            }
                        }
                        return true;
                    }
                    if(ubb == a_bb && !a_ci->comesBefore(ui)) { return false; }
                    return true;
                };
                bool uses_ok{true};
                for(auto const& use : r_ci->uses())
                {
                    auto* const ui{::llvm::dyn_cast<::llvm::Instruction>(use.getUser())};
                    if(!ui) { uses_ok = false; break; }
                    if(ui == a_ci || ui == and_op) { continue; }
                    if(collect_align_assume_chain(ui, dead_assumes)) { continue; }
                    if(!check_post_activate_user(ui, r_ci)) { uses_ok = false; break; }
                }
                if(uses_ok && and_op)
                {
                    for(auto const& use : and_op->uses())
                    {
                        auto* const ui{::llvm::dyn_cast<::llvm::Instruction>(use.getUser())};
                        if(!ui) { uses_ok = false; break; }
                        if(ui == or_op) { continue; }
                        if(collect_align_assume_chain(ui, dead_assumes)) { continue; }
                        if(!check_post_activate_user(ui, and_op)) { uses_ok = false; break; }
                    }
                }
                if(uses_ok && or_op)
                {
                    for(auto const& use : or_op->uses())
                    {
                        auto* const ui{::llvm::dyn_cast<::llvm::Instruction>(use.getUser())};
                        if(!ui) { uses_ok = false; break; }
                        if(ui == a_ci) { continue; }
                        if(collect_align_assume_chain(ui, dead_assumes)) { continue; }
                        if(!check_post_activate_user(ui, or_op)) { uses_ok = false; break; }
                    }
                }
                if(!uses_ok) { continue; }

                ::llvm::IRBuilder<> rb{a_ci};
                ::llvm::SmallVector<::llvm::Value*, 5> args{};
                for(unsigned ai{}, an{r_ci->arg_size()}; ai != an; ++ai)
                { args.push_back(r_ci->getArgOperand(ai)); }
                auto* const claim_ci{rb.CreateCall(r_slot.claim_fn->getFunctionType(), r_slot.claim_fn, args)};
                claim_ci->setCallingConv(r_ci->getCallingConv());
                claim_ci->setDoesNotThrow();
                r_slot.claim_fn->addFnAttr("uwvm.memtag.priv_op", "claim");
                r_slot.claim_fn->addFnAttr("uwvm.memtag.priv_granule", r_slot.one_granule ? "1" : "0");
                if(auto* const tbaa{a_ci->getMetadata(::llvm::LLVMContext::MD_tbaa)})
                { claim_ci->setMetadata(::llvm::LLVMContext::MD_tbaa, tbaa); }
                if(auto* const nz{r_ci->getMetadata("uwvm.memtag.nonzero_tag")})
                { claim_ci->setMetadata("uwvm.memtag.nonzero_tag", nz); }
                if(auto* const da{a_ci->getMetadata("uwvm.memtag.private.disjoint_activate")})
                { claim_ci->setMetadata("uwvm.memtag.private.disjoint_activate", da); }
                if(auto* const sp{a_ci->getMetadata("uwvm.memtag.private.span")})
                { claim_ci->setMetadata("uwvm.memtag.private.span", sp); }
                if(auto* const pmi{a_ci->getMetadata("uwvm.memtag.priv_mem_info")})
                { claim_ci->setMetadata("uwvm.memtag.priv_mem_info", pmi); }

                a_ci->replaceAllUsesWith(claim_ci);
                a_ci->eraseFromParent();
                for(auto* const inst : dead_assumes)
                {
                    if(inst && inst->use_empty()) { inst->eraseFromParent(); }
                }
                ::std::uint64_t const high{UINT64_C(15) << r_slot.tag_start};
                if(or_op)
                {
                    if(!or_op->use_empty())
                    {
                        ::llvm::Value* lo_op{or_op->getOperand(0) == and_op ? or_op->getOperand(1) : or_op->getOperand(0)};
                        rb.SetInsertPoint(claim_ci->getNextNode());
                        auto* const new_hi{rb.CreateAnd(claim_ci, rb.getInt64(high))};
                        auto* const new_or{rb.CreateOr(new_hi, lo_op)};
                        or_op->replaceAllUsesWith(new_or);
                        or_op->eraseFromParent();
                    }
                    else
                    {
                        ::llvm::Value* other_op0{or_op->getOperand(0)};
                        ::llvm::Value* other_op1{or_op->getOperand(1)};
                        or_op->eraseFromParent();
                        if(auto* i0{::llvm::dyn_cast<::llvm::Instruction>(other_op0)}; i0 && i0 != and_op && i0->use_empty())
                        { i0->eraseFromParent(); }
                        if(auto* i1{::llvm::dyn_cast<::llvm::Instruction>(other_op1)}; i1 && i1 != and_op && i1->use_empty())
                        { i1->eraseFromParent(); }
                    }
                }
                if(and_op)
                {
                    if(!and_op->use_empty())
                    {
                        rb.SetInsertPoint(claim_ci->getNextNode());
                        auto* const new_and{rb.CreateAnd(claim_ci, rb.getInt64(high))};
                        and_op->replaceAllUsesWith(new_and);
                    }
                    if(and_op->use_empty()) { and_op->eraseFromParent(); }
                }
                r_ci->replaceAllUsesWith(claim_ci);
                r_ci->eraseFromParent();
                changed = true;
            }
            return changed ? ::llvm::PreservedAnalyses::none() : ::llvm::PreservedAnalyses::all();
        }
    };

    // 100%-sound private-memory tag check elision via CFG forward must-analysis.
    // Eliminates ONLY shadow checks mathematically guaranteed to succeed on EVERY
    // path reaching the check:
    //   1. Accesses inside a freshly-claimed/stored private ADM16 span with no
    //      intervening shadow-modifying instruction/call.
    //   2. Redundant checks of a shadow granule already proven equal to the same
    //      expected tag on every incoming path (including single-granule collapse
    //      post-SROA via KnownBits + llvm.assume alignment).
    //   3. Sub-range checks [A + c] where both [A + lo] and [A + hi] (hi - lo <= 15)
    //      were already proven equal to the same expected tag on every incoming path.
    // Shared/atomic/volatile checks and deferred/logged modes are never touched.
    struct memtag_proven_safe_check_elision_pass : ::llvm::PassInfoMixin<memtag_proven_safe_check_elision_pass>
    {
        ::llvm::PreservedAnalyses run(::llvm::Function& function, ::llvm::FunctionAnalysisManager& fam)
        {
            if(function.size() > 20480u) { return ::llvm::PreservedAnalyses::all(); }
            using namespace ::llvm::PatternMatch;

            auto tbaa_name = [](::llvm::Instruction const& inst) -> ::llvm::StringRef
            {
                auto const* tag{inst.getMetadata(::llvm::LLVMContext::MD_tbaa)};
                if(!tag || tag->getNumOperands() < 2u) { return {}; }
                auto const* access{::llvm::dyn_cast_or_null<::llvm::MDNode>(tag->getOperand(1))};
                if(!access || access->getNumOperands() < 1u) { return {}; }
                if(auto const* str{::llvm::dyn_cast_or_null<::llvm::MDString>(access->getOperand(0))})
                { return str->getString(); }
                return {};
            };

            // Fast exit if the function has no private software shadow checks.
            bool has_shadow_load{};
            for(auto& block : function)
            {
                for(auto& inst : block)
                {
                    if(auto* load{::llvm::dyn_cast<::llvm::LoadInst>(&inst)};
                       load && !load->isAtomic() && !load->isVolatile() &&
                       load->getType()->isIntegerTy(8u) &&
                       tbaa_name(*load) == "uwvm.tbaa.memtag_shadow")
                    {
                        has_shadow_load = true;
                        break;
                    }
                    if(auto* ci{::llvm::dyn_cast<::llvm::CallInst>(&inst)})
                    {
                        if(auto* callee{ci->getCalledFunction()};
                           callee && (callee->hasFnAttribute("uwvm.memtag.outlined_chk1") ||
                                      callee->hasFnAttribute("uwvm.memtag.outlined_chk2")))
                        {
                            has_shadow_load = true;
                            break;
                        }
                    }
                }
                if(has_shadow_load) { break; }
            }
            if(!has_shadow_load) { return ::llvm::PreservedAnalyses::all(); }

            auto const& dl{function.getDataLayout()};
            auto& dt{fam.getResult<::llvm::DominatorTreeAnalysis>(function)};
            auto& ac{fam.getResult<::llvm::AssumptionAnalysis>(function)};

            // Detect single-memory shared reader-lease functions so we can track
            // lease-conditioned shadow facts across cold fallback merges and
            // bypass redundant hot-path shadow checks when the lease stayed held.
            ::llvm::Function* shared_acq_fn{};
            ::llvm::Function* shared_rel_fn{};
            ::llvm::Function* threaded_enter_fn{};
            ::llvm::Function* threaded_leave_fn{};
            bool multiple_shared_memories{};
            for(auto& block : function)
            {
                for(auto& inst : block)
                {
                    if(auto* ci{::llvm::dyn_cast<::llvm::CallInst>(&inst)})
                    {
                        if(auto* callee{ci->getCalledFunction()})
                        {
                            if(callee->hasFnAttribute("uwvm.memtag.shared_acquire"))
                            {
                                if(shared_acq_fn && shared_acq_fn != callee) { multiple_shared_memories = true; }
                                shared_acq_fn = callee;
                            }
                            else if(callee->hasFnAttribute("uwvm.memtag.shared_release"))
                            {
                                if(shared_rel_fn && shared_rel_fn != callee) { multiple_shared_memories = true; }
                                shared_rel_fn = callee;
                            }
                            else if(callee->hasFnAttribute("uwvm.memtag.threaded_scalar_enter"))
                            {
                                if(threaded_enter_fn && threaded_enter_fn != callee) { multiple_shared_memories = true; }
                                threaded_enter_fn = callee;
                            }
                            else if(callee->hasFnAttribute("uwvm.memtag.threaded_scalar_leave"))
                            {
                                if(threaded_leave_fn && threaded_leave_fn != callee) { multiple_shared_memories = true; }
                                threaded_leave_fn = callee;
                            }
                        }
                    }
                }
            }
            bool const shared_lease_mode{!multiple_shared_memories &&
                ((shared_acq_fn != nullptr) != (threaded_enter_fn != nullptr))};
            bool const threaded_scalar_mode{shared_lease_mode && threaded_enter_fn != nullptr};

            auto is_threaded_held_load = [](::llvm::Value const* v) -> bool
            {
                auto const* li{::llvm::dyn_cast_or_null<::llvm::LoadInst>(v)};
                return li && li->getMetadata("uwvm.memtag.threaded_held_load") != nullptr;
            };

            auto is_reader_alloca = [](::llvm::Value const* ptr) -> bool
            {
                if(!ptr) { return false; }
                auto const* ai{::llvm::dyn_cast<::llvm::AllocaInst>(ptr->stripPointerCasts())};
                return ai && (ai->getMetadata("uwvm.memtag.reader") != nullptr || ai->getName().starts_with("memtag.reader."));
            };

            auto is_lease_value = [&](::llvm::Value* root) -> bool
            {
                if(!shared_lease_mode || !root || !root->getType()->isIntegerTy(64u)) { return false; }
                ::llvm::SmallPtrSet<::llvm::Value*, 16> visited;
                ::llvm::SmallVector<::llvm::Value*, 16> work;
                work.push_back(root);
                bool saw_source{};
                while(!work.empty())
                {
                    auto* v{work.pop_back_val()};
                    if(!visited.insert(v).second) { continue; }
                    if(visited.size() > 32u) { return false; }
                    if(auto* ci{::llvm::dyn_cast<::llvm::ConstantInt>(v)})
                    {
                        if(!ci->isZero()) { return false; }
                        continue;
                    }
                    if(auto* call{::llvm::dyn_cast<::llvm::CallInst>(v)})
                    {
                        if(call->getCalledFunction() != shared_acq_fn) { return false; }
                        saw_source = true;
                        continue;
                    }
                    if(auto* load{::llvm::dyn_cast<::llvm::LoadInst>(v)})
                    {
                        if(load->isVolatile() || load->isAtomic() || !is_reader_alloca(load->getPointerOperand()))
                        { return false; }
                        saw_source = true;
                        continue;
                    }
                    if(auto* phi{::llvm::dyn_cast<::llvm::PHINode>(v)})
                    {
                        for(unsigned i{}, n{phi->getNumIncomingValues()}; i != n; ++i)
                        { work.push_back(phi->getIncomingValue(i)); }
                        continue;
                    }
                    if(auto* sel{::llvm::dyn_cast<::llvm::SelectInst>(v)})
                    {
                        work.push_back(sel->getTrueValue());
                        work.push_back(sel->getFalseValue());
                        continue;
                    }
                    return false;
                }
                return saw_source;
            };

            auto may_clobber_shadow = [&](::llvm::Instruction const& inst) -> bool
            {
                if(auto const* load{::llvm::dyn_cast<::llvm::LoadInst>(&inst)})
                {
                    if(load->isAtomic())
                    {
                        // Read-only polls (stop_byte / rwlock gate) and monotonic
                        // linear-data loads never release leases or alter shadow tags.
                        if(load->getMetadata("uwvm.memtag.readonly_poll") != nullptr) { return false; }
                        if(load->getOrdering() == ::llvm::AtomicOrdering::Monotonic)
                        {
                            if(tbaa_name(*load) == "uwvm.tbaa.linear_data") { return false; }
                            if(auto const* gv{::llvm::dyn_cast_or_null<::llvm::GlobalVariable>(
                                   load->getPointerOperand()->stripPointerCasts())};
                               gv && gv->getName().ends_with("_memtag_gate"))
                            { return false; }
                        }
                        return true;
                    }
                    if(!load->isVolatile()) { return false; }
                    auto const name{tbaa_name(*load)};
                    return name != "uwvm.tbaa.linear_data" && name != "uwvm.tbaa.memory_length";
                }
                if(auto const* store{::llvm::dyn_cast<::llvm::StoreInst>(&inst)})
                {
                    if(store->isAtomic())
                    {
                        if(store->getOrdering() == ::llvm::AtomicOrdering::Monotonic &&
                           tbaa_name(*store) == "uwvm.tbaa.linear_data")
                        { return false; }
                        return true;
                    }
                    auto const name{tbaa_name(*store)};
                    if(name == "uwvm.tbaa.linear_data") { return false; }
                    if(!store->isVolatile())
                    {
                        if(auto const* ai{::llvm::dyn_cast<::llvm::AllocaInst>(
                               store->getPointerOperand()->stripPointerCasts())})
                        {
                            // Never treat shared reader-lease state updates as benign.
                            if(ai->getMetadata("uwvm.memtag.reader") != nullptr || ai->getName().starts_with("memtag.reader.")) { return true; }
                            return false;
                        }
                    }
                    return true;
                }
                if(auto const* call{::llvm::dyn_cast<::llvm::CallBase>(&inst)})
                {
                    if(::llvm::isa<::llvm::AssumeInst>(call)) { return false; }
                    if(call->getMetadata("uwvm.memtag.linear_data_move") != nullptr) { return false; }
                    if(auto const* intr{::llvm::dyn_cast<::llvm::IntrinsicInst>(call)};
                       intr && intr->isLifetimeStartOrEnd())
                    { return false; }
                    return !(call->doesNotAccessMemory() || call->onlyReadsMemory());
                }
                return inst.mayWriteToMemory();
            };

            auto safe_known_bits = [&](::llvm::Value* v, ::llvm::Instruction* cxt)
            {
                auto* use_cxt{cxt};
                if(use_cxt)
                {
                    if(auto* vi{::llvm::dyn_cast<::llvm::Instruction>(v)}; vi && !dt.dominates(vi, use_cxt))
                    { use_cxt = nullptr; }
                }
                return ::llvm::computeKnownBits(v, dl, &ac, use_cxt, &dt);
            };

            auto is_exact_low_mask = [&](::llvm::Value* inner, ::std::uint64_t m, ::std::uint64_t target,
                                         ::llvm::Instruction* cxt) -> bool
            {
                if(m == target) { return true; }
                if((m & ~target) != 0u || (m | UINT64_C(0xf)) != target) { return false; }
                auto const kb{safe_known_bits(inner, cxt)};
                return (kb.Zero.getZExtValue() & (target & ~m)) == (target & ~m);
            };

            auto canonical_addr_root = [&](::llvm::Value* v, ::llvm::Instruction* cxt = nullptr) -> ::llvm::Value*
            {
                auto is_any_addr_mask = [&](::llvm::Value* inner, ::std::uint64_t m, ::llvm::Instruction* use_cxt,
                                            ::std::uint64_t& matched_lm) -> bool
                {
                    for(::std::uint64_t const target : {
                        UINT64_C(0x0000ffffffffffff),
                        UINT64_C(0x00ffffffffffffff),
                        UINT64_C(0x0fffffffffffffff),
                        UINT64_C(0xf0ffffffffffffff)})
                    {
                        if(is_exact_low_mask(inner, m, target, use_cxt))
                        {
                            matched_lm = target;
                            return true;
                        }
                    }
                    return false;
                };
                for(unsigned depth{}; depth != 6u && v != nullptr; ++depth)
                {
                    ::llvm::Value* inner{};
                    ::llvm::ConstantInt* mask{};
                    if(match(v, m_c_And(m_Value(inner), m_ConstantInt(mask))))
                    {
                        auto const m{mask->getZExtValue()};
                        auto* const use_cxt{cxt ? cxt : ::llvm::dyn_cast<::llvm::Instruction>(v)};
                        ::std::uint64_t matched_lm{};
                        if(is_any_addr_mask(inner, m, use_cxt, matched_lm))
                        { v = inner; continue; }
                    }
                    // Unwrap recomposed tagged pointer: or(and(base, low_mask), high_tag_bits)
                    ::llvm::Value* a{};
                    ::llvm::Value* b{};
                    if(match(v, m_Or(m_Value(a), m_Value(b))))
                    {
                        auto unwrap_low = [&](::llvm::Value* lo, ::llvm::Value* hi) -> ::llvm::Value*
                        {
                            auto is_hi_only = [&](::std::uint64_t lm, bool check_both) -> bool
                            {
                                ::llvm::ConstantInt* hi_mask{};
                                ::llvm::Value* tmp{};
                                if(match(hi, m_c_And(m_Value(tmp), m_ConstantInt(hi_mask))) &&
                                   (hi_mask->getZExtValue() & lm) == 0u)
                                { return true; }
                                if(lm != UINT64_C(0xf0ffffffffffffff))
                                {
                                    ::llvm::ConstantInt* sh{};
                                    unsigned const min_sh{check_both ? 48u :
                                        (lm == UINT64_C(0x0000ffffffffffff) ? 48u :
                                        (lm == UINT64_C(0x00ffffffffffffff) ? 56u : 60u))};
                                    if(match(hi, m_Shl(m_Value(tmp), m_ConstantInt(sh))) &&
                                       sh->getZExtValue() >= min_sh)
                                    { return true; }
                                }
                                return false;
                            };
                            if(auto const* lo_ci{::llvm::dyn_cast<::llvm::ConstantInt>(lo)};
                               lo_ci && lo_ci->getBitWidth() == 64u && lo_ci->getZExtValue() <= UINT64_C(0x0000ffffffffffff))
                            {
                                if(is_hi_only(UINT64_C(0x0000ffffffffffff), true)) { return lo; }
                                return nullptr;
                            }
                            ::llvm::Value* base{};
                            ::llvm::ConstantInt* lo_mask{};
                            if(!match(lo, m_c_And(m_Value(base), m_ConstantInt(lo_mask))))
                            { return nullptr; }
                            auto const lm{lo_mask->getZExtValue()};
                            auto* const lo_cxt{cxt ? cxt : ::llvm::dyn_cast<::llvm::Instruction>(lo)};
                            ::std::uint64_t eff_lm{};
                            if(!is_any_addr_mask(base, lm, lo_cxt, eff_lm)) { return nullptr; }
                            if(is_hi_only(eff_lm, eff_lm == UINT64_C(0x0000ffffffffffff))) { return base; }
                            return nullptr;
                        };
                        if(auto* base{unwrap_low(a, b)}) { v = base; continue; }
                        if(auto* base{unwrap_low(b, a)}) { v = base; continue; }
                    }
                    break;
                }
                return v;
            };

            struct perm_extent
            {
                ::std::uint64_t first_g{};
                ::std::uint64_t last_g{};
            };
            struct shadow_desc
            {
                ::llvm::Value* canon_key{};
                ::llvm::GlobalVariable* key_gv{};
                ::std::uint64_t host_addr{};
                ::std::uint64_t byte_extent{};
                ::std::int64_t mem_idx{-1};
                ::std::uint64_t max_bytes{};
                ::llvm::MDNode const* perm_md{};
                mutable bool perm_loaded{};
                mutable ::llvm::SmallVector<perm_extent, 32> perm_extents{};
            };
            ::llvm::SmallVector<shadow_desc, 4> shadow_descs{};
            if(auto const* nmd{function.getParent()->getNamedMetadata("uwvm.memtag.shadow.descriptors")})
            {
                for(unsigned i{}, n{nmd->getNumOperands()}; i != n; ++i)
                {
                    auto const* entry{nmd->getOperand(i)};
                    if(!entry || entry->getNumOperands() < 6u) { continue; }
                    shadow_desc d{};
                    d.key_gv = ::llvm::mdconst::dyn_extract_or_null<::llvm::GlobalVariable>(entry->getOperand(0));
                    if(auto const* c{::llvm::mdconst::dyn_extract_or_null<::llvm::ConstantInt>(entry->getOperand(1))})
                    { d.host_addr = c->getZExtValue(); }
                    if(auto const* c{::llvm::mdconst::dyn_extract_or_null<::llvm::ConstantInt>(entry->getOperand(2))})
                    { d.byte_extent = c->getZExtValue(); }
                    if(auto const* c{::llvm::mdconst::dyn_extract_or_null<::llvm::ConstantInt>(entry->getOperand(3))})
                    { d.mem_idx = static_cast<::std::int64_t>(c->getZExtValue()); }
                    if(auto const* c{::llvm::mdconst::dyn_extract_or_null<::llvm::ConstantInt>(entry->getOperand(4))})
                    { d.max_bytes = c->getZExtValue(); }
                    d.perm_md = ::llvm::dyn_cast_or_null<::llvm::MDNode>(entry->getOperand(5));
                    if(d.key_gv != nullptr) { d.canon_key = d.key_gv; }
                    else if(d.host_addr != 0u)
                    { d.canon_key = ::llvm::ConstantInt::get(::llvm::Type::getInt64Ty(function.getContext()), d.host_addr); }
                    if(d.canon_key != nullptr) { shadow_descs.push_back(::std::move(d)); }
                }
            }

            auto extract_const_ptr_addr = [](::llvm::Value* v, ::std::uint64_t& addr) -> bool
            {
                if(!v) { return false; }
                v = v->stripPointerCasts();
                if(auto* const ce{::llvm::dyn_cast<::llvm::ConstantExpr>(v)};
                   ce && ce->getOpcode() == ::llvm::Instruction::IntToPtr)
                {
                    if(auto* const ci{::llvm::dyn_cast<::llvm::ConstantInt>(ce->getOperand(0))};
                       ci && ci->getBitWidth() <= 64u)
                    { addr = ci->getZExtValue(); return true; }
                }
                return false;
            };

            auto find_shadow_desc = [&](::llvm::Value* tags) -> shadow_desc const*
            {
                if(!tags) { return nullptr; }
                auto* const stripped{tags->stripPointerCasts()};
                for(auto const& d : shadow_descs)
                {
                    if(d.canon_key == stripped || (d.key_gv && d.key_gv == stripped)) { return &d; }
                }
                if(auto* const li{::llvm::dyn_cast<::llvm::LoadInst>(stripped)})
                {
                    auto* const slot{li->getPointerOperand()->stripPointerCasts()};
                    for(auto const& d : shadow_descs) { if(d.key_gv && d.key_gv == slot) { return &d; } }
                }
                else if(auto* const itp{::llvm::dyn_cast<::llvm::IntToPtrInst>(stripped)})
                {
                    if(auto* const li2{::llvm::dyn_cast<::llvm::LoadInst>(itp->getOperand(0))})
                    {
                        auto* const slot{li2->getPointerOperand()->stripPointerCasts()};
                        for(auto const& d : shadow_descs) { if(d.key_gv && d.key_gv == slot) { return &d; } }
                    }
                }
                ::std::uint64_t addr{};
                if(extract_const_ptr_addr(stripped, addr))
                {
                    for(auto const& d : shadow_descs)
                    {
                        if(d.host_addr != 0u && d.host_addr == addr) { return &d; }
                    }
                }
                return nullptr;
            };

            auto canonical_shadow_key = [&](::llvm::Value* tags) -> ::llvm::Value*
            {
                if(!tags) { return nullptr; }
                if(auto const* d{find_shadow_desc(tags)}) { return d->canon_key; }
                return tags->stripPointerCasts();
            };

            auto extract_shadow_gep = [&](::llvm::Value* ptr, ::llvm::Value*& out_tags, ::llvm::Value*& out_idx) -> bool
            {
                if(!ptr) { return false; }
                auto* const i64_ty{::llvm::Type::getInt64Ty(function.getContext())};
                if(auto* const gep{::llvm::dyn_cast<::llvm::GEPOperator>(ptr)})
                {
                    ::llvm::Value* base{};
                    ::llvm::Value* idx{};
                    if(gep->getNumIndices() == 1u && gep->getSourceElementType()->isIntegerTy(8u))
                    {
                        base = gep->getPointerOperand()->stripPointerCasts();
                        idx = gep->getOperand(1);
                    }
                    else if(gep->getNumIndices() == 2u)
                    {
                        if(auto* const arr{::llvm::dyn_cast<::llvm::ArrayType>(gep->getSourceElementType())};
                           arr && arr->getElementType()->isIntegerTy(8u))
                        {
                            if(auto* const z0{::llvm::dyn_cast<::llvm::ConstantInt>(gep->getOperand(1))}; z0 && z0->isZero())
                            {
                                base = gep->getPointerOperand()->stripPointerCasts();
                                idx = gep->getOperand(2);
                            }
                        }
                    }
                    if(!base)
                    {
                        ::llvm::APInt const_off{dl.getIndexSizeInBits(gep->getPointerAddressSpace()), 0u};
                        if(gep->accumulateConstantOffset(dl, const_off) && !const_off.isNegative() && const_off.getActiveBits() <= 64u)
                        {
                            auto* const cand{gep->getPointerOperand()->stripPointerCasts()};
                            if(find_shadow_desc(cand) != nullptr)
                            {
                                base = cand;
                                idx = ::llvm::ConstantInt::get(i64_ty, const_off.getZExtValue());
                            }
                        }
                    }
                    if(base && idx)
                    {
                        ::std::uint64_t baddr{};
                        if(extract_const_ptr_addr(base, baddr))
                        {
                            for(auto const& d : shadow_descs)
                            {
                                if(d.host_addr != 0u && baddr >= d.host_addr && baddr - d.host_addr < d.byte_extent)
                                {
                                    auto const delta{baddr - d.host_addr};
                                    if(delta == 0u)
                                    {
                                        out_tags = d.canon_key;
                                        out_idx = idx;
                                        return true;
                                    }
                                    if(auto* const ici{::llvm::dyn_cast<::llvm::ConstantInt>(idx)};
                                       ici && ici->getBitWidth() <= 64u && ici->getZExtValue() <= UINT64_MAX - delta)
                                    {
                                        out_tags = d.canon_key;
                                        out_idx = ::llvm::ConstantInt::get(i64_ty, delta + ici->getZExtValue());
                                        return true;
                                    }
                                }
                            }
                        }
                        out_tags = canonical_shadow_key(base);
                        out_idx = idx;
                        return true;
                    }
                    return false;
                }
                // Constant-folded GEP on owned_address: gep(i8, inttoptr(base), off) -> inttoptr(base + off).
                ::std::uint64_t addr{};
                if(extract_const_ptr_addr(ptr, addr))
                {
                    for(auto const& d : shadow_descs)
                    {
                        if(d.host_addr != 0u && addr >= d.host_addr && addr - d.host_addr < d.byte_extent)
                        {
                            out_tags = d.canon_key;
                            out_idx = ::llvm::ConstantInt::get(i64_ty, addr - d.host_addr);
                            return true;
                        }
                    }
                }
                if(auto const* d{find_shadow_desc(ptr)})
                {
                    out_tags = d->canon_key;
                    out_idx = ::llvm::ConstantInt::get(i64_ty, 0u);
                    return true;
                }
                return false;
            };

            auto shadow_max_bytes = [&](::llvm::Value* tags) -> ::std::uint64_t
            {
                if(auto const* d{find_shadow_desc(tags)}) { return d->max_bytes; }
                auto const* gv{::llvm::dyn_cast_or_null<::llvm::GlobalVariable>(tags ? tags->stripPointerCasts() : nullptr)};
                if(!gv) { return 0u; }
                auto const* md{gv->getMetadata("uwvm.memtag.shadow.max_bytes")};
                if(!md || md->getNumOperands() < 1u) { return 0u; }
                if(auto const* ci{::llvm::mdconst::dyn_extract<::llvm::ConstantInt>(md->getOperand(0))})
                { return ci->getZExtValue(); }
                return 0u;
            };

            auto lookup_perm_extent = [&](::llvm::Value* tags, ::std::uint64_t g_lo, ::std::uint64_t g_hi) -> perm_extent const*
            {
                if(!tags || g_lo > g_hi) { return nullptr; }
                auto const* d{find_shadow_desc(tags)};
                if(!d) { return nullptr; }
                if(!d->perm_loaded)
                {
                    d->perm_loaded = true;
                    if(auto const* pmd{d->perm_md})
                    {
                        auto const pn{pmd->getNumOperands() / 2u};
                        d->perm_extents.reserve(pn);
                        bool sorted{true};
                        ::std::uint64_t prev_first{};
                        for(unsigned k{}; k != pn; ++k)
                        {
                            auto const* c0{::llvm::mdconst::dyn_extract_or_null<::llvm::ConstantInt>(pmd->getOperand(k * 2u))};
                            auto const* c1{::llvm::mdconst::dyn_extract_or_null<::llvm::ConstantInt>(pmd->getOperand(k * 2u + 1u))};
                            if(c0 && c1 && c0->getZExtValue() <= c1->getZExtValue())
                            {
                                auto const fg{c0->getZExtValue()};
                                if(!d->perm_extents.empty() && fg < prev_first) { sorted = false; }
                                prev_first = fg;
                                d->perm_extents.push_back({fg, c1->getZExtValue()});
                            }
                        }
                        if(!sorted)
                        {
                            ::std::sort(d->perm_extents.begin(), d->perm_extents.end(),
                                [](perm_extent a, perm_extent b) { return a.first_g < b.first_g; });
                        }
                    }
                }
                if(d->perm_extents.empty()) { return nullptr; }
                auto const& vec{d->perm_extents};
                auto pos{::std::upper_bound(vec.begin(), vec.end(), g_lo,
                    [](::std::uint64_t val, perm_extent e) { return val < e.first_g; })};
                if(pos == vec.begin()) { return nullptr; }
                --pos;
                return (pos->first_g <= g_lo && g_hi <= pos->last_g) ? &*pos : nullptr;
            };

            auto clamp_from_dom_icmp = [&](::llvm::Value* val, ::llvm::Instruction* cxt,
                                           ::std::uint64_t& lo, ::std::uint64_t& hi)
            {
                if(!cxt || !val || !val->getType()->isIntegerTy()) { return; }
                auto const bw{val->getType()->getIntegerBitWidth()};
                if(bw == 0u || bw > 64u) { return; }
                ::std::uint64_t const type_max{bw == 64u ? UINT64_MAX : ((UINT64_C(1) << bw) - 1u)};
                auto* const use_bb{cxt->getParent()};
                unsigned seen{};
                for(auto* u : val->users())
                {
                    if(++seen > 16u) { break; }
                    auto* const cmp{::llvm::dyn_cast<::llvm::ICmpInst>(u)};
                    if(!cmp) { continue; }
                    ::llvm::ConstantInt* bound_ci{};
                    auto pred{cmp->getPredicate()};
                    if(cmp->getOperand(0) == val)
                    { bound_ci = ::llvm::dyn_cast<::llvm::ConstantInt>(cmp->getOperand(1)); }
                    else if(cmp->getOperand(1) == val)
                    {
                        bound_ci = ::llvm::dyn_cast<::llvm::ConstantInt>(cmp->getOperand(0));
                        pred = cmp->getSwappedPredicate();
                    }
                    if(!bound_ci || bound_ci->getBitWidth() > 64u) { continue; }
                    auto const c{bound_ci->getZExtValue()};
                    unsigned br_seen{};
                    for(auto* cu : cmp->users())
                    {
                        if(++br_seen > 4u) { break; }
                        auto* const br{::llvm::dyn_cast<::llvm::BranchInst>(cu)};
                        if(!br || !br->isConditional() || br->getCondition() != cmp ||
                           br->getSuccessor(0) == br->getSuccessor(1))
                        { continue; }
                        auto* const pred_bb{br->getParent()};
                        for(unsigned si{}; si != 2u; ++si)
                        {
                            if(!dt.dominates(::llvm::BasicBlockEdge{pred_bb, br->getSuccessor(si)}, use_bb))
                            { continue; }
                            auto const eff_pred{si == 0u ? pred : ::llvm::ICmpInst::getInversePredicate(pred)};
                            if(eff_pred == ::llvm::ICmpInst::ICMP_ULT)
                            { if(c > 0u) { hi = ::std::min(hi, c - 1u); } }
                            else if(eff_pred == ::llvm::ICmpInst::ICMP_ULE)
                            { hi = ::std::min(hi, c); }
                            else if(eff_pred == ::llvm::ICmpInst::ICMP_EQ)
                            { lo = ::std::max(lo, c); hi = ::std::min(hi, c); }
                            else if(eff_pred == ::llvm::ICmpInst::ICMP_UGE)
                            { lo = ::std::max(lo, c); }
                            else if(eff_pred == ::llvm::ICmpInst::ICMP_UGT)
                            { if(c < type_max) { lo = ::std::max(lo, c + 1u); } }
                            else if(eff_pred == ::llvm::ICmpInst::ICMP_SLT && !bound_ci->isNegative())
                            {
                                auto const kb{safe_known_bits(val, cxt)};
                                if(kb.isNonNegative() && c > 0u) { hi = ::std::min(hi, c - 1u); }
                            }
                            else if(eff_pred == ::llvm::ICmpInst::ICMP_SLE && !bound_ci->isNegative())
                            {
                                auto const kb{safe_known_bits(val, cxt)};
                                if(kb.isNonNegative()) { hi = ::std::min(hi, c); }
                            }
                        }
                    }
                }
                if(lo > hi) { lo = 0u; hi = type_max; }
            };

            // 100%-sound unsigned range analysis for 48-bit effective addresses,
            // shadow granule indices, and bounded array/table offsets.
            auto compute_u_range = [&](auto& self, ::llvm::Value* v, ::llvm::Instruction* cxt,
                                       unsigned depth, ::std::uint64_t& lo, ::std::uint64_t& hi) -> bool
            {
                if(!v || !v->getType()->isIntegerTy() || depth > 8u) { return false; }
                auto const bw{v->getType()->getIntegerBitWidth()};
                if(bw == 0u || bw > 64u) { return false; }
                auto finish = [&](::std::uint64_t rlo, ::std::uint64_t rhi) -> bool
                {
                    if(cxt) { clamp_from_dom_icmp(v, cxt, rlo, rhi); }
                    lo = rlo; hi = rhi;
                    return true;
                };
                if(auto* const ci{::llvm::dyn_cast<::llvm::ConstantInt>(v)})
                {
                    lo = hi = ci->getZExtValue();
                    return true;
                }
                if(auto* const ze{::llvm::dyn_cast<::llvm::ZExtInst>(v)})
                {
                    ::std::uint64_t alo{}, ahi{};
                    if(self(self, ze->getOperand(0), cxt, depth + 1u, alo, ahi))
                    { return finish(alo, ahi); }
                }
                if(auto* const tr{::llvm::dyn_cast<::llvm::TruncInst>(v)})
                {
                    ::std::uint64_t const mask{bw == 64u ? UINT64_MAX : ((UINT64_C(1) << bw) - 1u)};
                    ::std::uint64_t alo{}, ahi{};
                    if(self(self, tr->getOperand(0), cxt, depth + 1u, alo, ahi) && ahi <= mask)
                    { return finish(alo, ahi); }
                }
                ::llvm::Value* a{}; ::llvm::Value* b{};
                ::llvm::ConstantInt* ci{};
                if(match(v, m_URem(m_Value(a), m_ConstantInt(ci))) && !ci->isZero())
                {
                    auto const d{ci->getZExtValue()};
                    ::std::uint64_t rhi{d - 1u};
                    ::std::uint64_t alo{}, ahi{};
                    if(self(self, a, cxt, depth + 1u, alo, ahi))
                    { rhi = ::std::min(rhi, ahi); }
                    return finish(0u, rhi);
                }
                if(match(v, m_UDiv(m_Value(a), m_ConstantInt(ci))) && !ci->isZero())
                {
                    auto const d{ci->getZExtValue()};
                    ::std::uint64_t alo{}, ahi{};
                    if(self(self, a, cxt, depth + 1u, alo, ahi))
                    { return finish(alo / d, ahi / d); }
                }
                if(match(v, m_c_Mul(m_Value(a), m_ConstantInt(ci))))
                {
                    auto const d{ci->getZExtValue()};
                    if(d == 0u) { return finish(0u, 0u); }
                    ::std::uint64_t const type_max{bw == 64u ? UINT64_MAX : ((UINT64_C(1) << bw) - 1u)};
                    ::std::uint64_t alo{}, ahi{};
                    if(self(self, a, cxt, depth + 1u, alo, ahi) && ahi <= type_max / d)
                    { return finish(alo * d, ahi * d); }
                }
                if(match(v, m_LShr(m_Value(a), m_ConstantInt(ci))) && ci->getZExtValue() < bw)
                {
                    ::std::uint64_t alo{}, ahi{};
                    if(self(self, a, cxt, depth + 1u, alo, ahi))
                    {
                        auto const s{static_cast<unsigned>(ci->getZExtValue())};
                        return finish(alo >> s, ahi >> s);
                    }
                }
                if(match(v, m_Shl(m_Value(a), m_ConstantInt(ci))) && ci->getZExtValue() < 48u && ci->getZExtValue() < bw)
                {
                    ::std::uint64_t const type_max{bw == 64u ? UINT64_MAX : ((UINT64_C(1) << bw) - 1u)};
                    ::std::uint64_t alo{}, ahi{};
                    if(self(self, a, cxt, depth + 1u, alo, ahi))
                    {
                        auto const s{static_cast<unsigned>(ci->getZExtValue())};
                        if(ahi <= (type_max >> s))
                        { return finish(alo << s, ahi << s); }
                    }
                }
                if(match(v, m_c_And(m_Value(a), m_ConstantInt(ci))))
                {
                    auto const m{ci->getZExtValue()};
                    auto* const use_cxt{cxt ? cxt : ::llvm::dyn_cast<::llvm::Instruction>(v)};
                    auto unwrap_masked = [&](::llvm::Value* target_val, ::std::uint64_t eff_m,
                                             ::std::uint64_t& out_lo, ::std::uint64_t& out_hi) -> bool
                    {
                        auto unwrap_low_masked = [&](auto& u_self, ::llvm::Value* x, unsigned ud,
                                                     ::std::uint64_t& ulo, ::std::uint64_t& uhi) -> bool
                        {
                            if(!x || ud > 6u) { return false; }
                            if(auto* const xci{::llvm::dyn_cast<::llvm::ConstantInt>(x)})
                            { ulo = uhi = xci->getZExtValue() & eff_m; return true; }
                            ::llvm::Value* oa{}; ::llvm::Value* ob{};
                            if(match(x, m_Or(m_Value(oa), m_Value(ob))))
                            {
                                auto is_hi_only = [&](::llvm::Value* hv) -> bool
                                {
                                    ::llvm::ConstantInt* shc{}; ::llvm::Value* tmp{};
                                    if(eff_m != 0xf0ffffffffffffffULL)
                                    {
                                        unsigned const min_sh{eff_m == 0x0000ffffffffffffULL ? 48u :
                                            (eff_m == 0x00ffffffffffffffULL ? 56u : 60u)};
                                        if(match(hv, m_Shl(m_Value(tmp), m_ConstantInt(shc))) &&
                                           shc->getZExtValue() >= min_sh)
                                        { return true; }
                                    }
                                    ::llvm::ConstantInt* hmc{};
                                    if(match(hv, m_c_And(m_Value(tmp), m_ConstantInt(hmc))) && (hmc->getZExtValue() & eff_m) == 0u)
                                    { return true; }
                                    return false;
                                };
                                if(is_hi_only(ob)) { return u_self(u_self, oa, ud + 1u, ulo, uhi); }
                                if(is_hi_only(oa)) { return u_self(u_self, ob, ud + 1u, ulo, uhi); }
                            }
                            if(match(x, m_Add(m_Value(oa), m_Value(ob))))
                            {
                                ::std::uint64_t al{}, ah{}, bl{}, bh{};
                                if(u_self(u_self, oa, ud + 1u, al, ah) && u_self(u_self, ob, ud + 1u, bl, bh) &&
                                   ah <= eff_m && bh <= eff_m && ah <= eff_m - bh)
                                { ulo = al + bl; uhi = ah + bh; return true; }
                            }
                            ::std::uint64_t tl{}, th{};
                            if(self(self, x, cxt, depth + 2u, tl, th) && th <= eff_m)
                            { ulo = tl; uhi = th; return true; }
                            return false;
                        };
                        return unwrap_low_masked(unwrap_low_masked, target_val, 0u, out_lo, out_hi);
                    };
                    auto match_adm_mask_target = [&](::llvm::Value* base_v, ::std::uint64_t raw_m,
                                                     ::std::uint64_t& eff_m_out) -> bool
                    {
                        for(::std::uint64_t const target : {
                            UINT64_C(0x0000ffffffffffff),
                            UINT64_C(0x00ffffffffffffff),
                            UINT64_C(0x0fffffffffffffff),
                            UINT64_C(0xf0ffffffffffffff)})
                        {
                            if(is_exact_low_mask(base_v, raw_m, target, use_cxt))
                            {
                                eff_m_out = target;
                                return true;
                            }
                        }
                        return false;
                    };
                    ::std::uint64_t eff_m{};
                    ::llvm::Value* la{}; ::llvm::ConstantInt* lsh_ci{};
                    if(match_adm_mask_target(a, m, eff_m))
                    {
                        ::std::uint64_t ulo{}, uhi{};
                        if(unwrap_masked(a, eff_m, ulo, uhi))
                        { return finish(ulo, uhi); }
                    }
                    else if(match(a, m_LShr(m_Value(la), m_ConstantInt(lsh_ci))) &&
                            lsh_ci->getZExtValue() >= 1u && lsh_ci->getZExtValue() <= 16u)
                    {
                        auto const s_sh{static_cast<unsigned>(lsh_ci->getZExtValue())};
                        if(m <= (UINT64_MAX >> s_sh))
                        {
                            ::std::uint64_t const full_m{(m << s_sh) | ((UINT64_C(1) << s_sh) - 1u)};
                            if(match_adm_mask_target(la, full_m, eff_m))
                            {
                                ::std::uint64_t ulo{}, uhi{};
                                if(unwrap_masked(la, eff_m, ulo, uhi))
                                { return finish(ulo >> s_sh, uhi >> s_sh); }
                            }
                        }
                    }
                    {
                        auto const kb{safe_known_bits(v, cxt)};
                        ::std::uint64_t rlo{kb.getMinValue().getZExtValue()};
                        ::std::uint64_t rhi{::std::min(kb.getMaxValue().getZExtValue(), m)};
                        ::std::uint64_t alo{}, ahi{};
                        if(self(self, a, cxt, depth + 1u, alo, ahi))
                        { rhi = ::std::min(rhi, ahi); }
                        if(rlo <= rhi) { return finish(rlo, rhi); }
                    }
                }
                // Recognize exact unsigned remainder: x - (x / D) * D  or  x + (x / D) * (-D)
                // where quotient is exact UDiv(x, D) or proven-exact magic multiply (x * M) >> S.
                auto try_exact_rem = [&](::llvm::Value* x, ::llvm::Value* q, ::std::uint64_t d) -> bool
                {
                    if(!x || !q || d == 0u || d >= (UINT64_C(1) << 30)) { return false; }
                    ::llvm::Value* ux{}; ::llvm::ConstantInt* ud{};
                    if(match(q, m_UDiv(m_Value(ux), m_ConstantInt(ud))) && ux == x && ud->getZExtValue() == d)
                    { return true; }
                    ::llvm::Value* mul_v{}; ::llvm::ConstantInt* sh_ci{};
                    if(match(q, m_LShr(m_Value(mul_v), m_ConstantInt(sh_ci))))
                    {
                        ::llvm::Value* mx{}; ::llvm::ConstantInt* m_ci{};
                        if(match(mul_v, m_c_Mul(m_Value(mx), m_ConstantInt(m_ci))) && mx == x)
                        {
                            auto const mul_bw{mul_v->getType()->getIntegerBitWidth()};
                            auto const s{sh_ci->getZExtValue()};
                            auto const mval{m_ci->getZExtValue()};
                            if(mul_bw <= 64u && s > 0u && s < mul_bw && mval > 0u)
                            {
                                ::std::uint64_t xlo{}, xhi{};
                                if(self(self, x, cxt, depth + 2u, xlo, xhi))
                                {
                                    ::llvm::APInt const ap_xhi{128u, xhi};
                                    ::llvm::APInt const ap_m{128u, mval};
                                    ::llvm::APInt const ap_d{128u, d};
                                    ::llvm::APInt const ap_lim{::llvm::APInt{128u, 1u} << mul_bw};
                                    if((ap_xhi * ap_m).ult(ap_lim))
                                    {
                                        ::llvm::APInt const pow2s{::llvm::APInt{128u, 1u} << static_cast<unsigned>(s)};
                                        ::llvm::APInt const md{ap_m * ap_d};
                                        if(md.uge(pow2s))
                                        {
                                            ::llvm::APInt const lhs{
                                                ::llvm::APInt{128u, xhi / d} * (md - pow2s) +
                                                ::llvm::APInt{128u, d - 1u} * ap_m};
                                            if(lhs.ult(pow2s)) { return true; }
                                        }
                                    }
                                }
                            }
                        }
                    }
                    return false;
                };
                if(match(v, m_Sub(m_Value(a), m_Value(b))))
                {
                    ::llvm::Value* q{}; ::llvm::ConstantInt* dci{};
                    if(match(b, m_c_Mul(m_Value(q), m_ConstantInt(dci))) &&
                       try_exact_rem(a, q, dci->getZExtValue()))
                    { return finish(0u, dci->getZExtValue() - 1u); }
                }
                if(match(v, m_Add(m_Value(a), m_Value(b))))
                {
                    auto check_add_rem = [&](::llvm::Value* x, ::llvm::Value* neg_prod) -> ::std::uint64_t
                    {
                        ::llvm::Value* q{}; ::llvm::ConstantInt* neg_ci{};
                        if(match(neg_prod, m_c_Mul(m_Value(q), m_ConstantInt(neg_ci))))
                        {
                            auto const pos_ap{-neg_ci->getValue()};
                            if(pos_ap.getActiveBits() <= 30u)
                            {
                                auto const d{pos_ap.getZExtValue()};
                                if(try_exact_rem(x, q, d)) { return d; }
                            }
                        }
                        return 0u;
                    };
                    if(auto const d{check_add_rem(a, b)}; d != 0u) { return finish(0u, d - 1u); }
                    if(auto const d{check_add_rem(b, a)}; d != 0u) { return finish(0u, d - 1u); }
                    ::std::uint64_t const type_max{bw == 64u ? UINT64_MAX : ((UINT64_C(1) << bw) - 1u)};
                    ::std::uint64_t alo{}, ahi{}, blo{}, bhi{};
                    if(self(self, a, cxt, depth + 1u, alo, ahi) &&
                       self(self, b, cxt, depth + 1u, blo, bhi) &&
                       ahi <= type_max - bhi)
                    { return finish(alo + blo, ahi + bhi); }
                }
                if(match(v, m_Or(m_Value(a), m_Value(b))))
                {
                    ::std::uint64_t const type_max{bw == 64u ? UINT64_MAX : ((UINT64_C(1) << bw) - 1u)};
                    ::std::uint64_t alo{}, ahi{}, blo{}, bhi{};
                    if(self(self, a, cxt, depth + 1u, alo, ahi) &&
                       self(self, b, cxt, depth + 1u, blo, bhi) &&
                       ahi <= type_max - bhi)
                    {
                        // Bitwise OR is always <= sum and >= max; exact sum if disjoint constant bits.
                        ::std::uint64_t rlo{::std::max(alo, blo)};
                        if(auto* const bci{::llvm::dyn_cast<::llvm::ConstantInt>(b)})
                        {
                            auto const kba{safe_known_bits(a, cxt)};
                            if((kba.Zero.getZExtValue() & bci->getZExtValue()) == bci->getZExtValue())
                            { rlo = alo + blo; }
                        }
                        else if(auto* const aci{::llvm::dyn_cast<::llvm::ConstantInt>(a)})
                        {
                            auto const kbb{safe_known_bits(b, cxt)};
                            if((kbb.Zero.getZExtValue() & aci->getZExtValue()) == aci->getZExtValue())
                            { rlo = alo + blo; }
                        }
                        return finish(rlo, ahi + bhi);
                    }
                }
                if(auto* const sel{::llvm::dyn_cast<::llvm::SelectInst>(v)})
                {
                    ::std::uint64_t tlo{}, thi{}, flo{}, fhi{};
                    if(self(self, sel->getTrueValue(), cxt, depth + 1u, tlo, thi) &&
                       self(self, sel->getFalseValue(), cxt, depth + 1u, flo, fhi))
                    { return finish(::std::min(tlo, flo), ::std::max(thi, fhi)); }
                }
                auto const kb{safe_known_bits(v, cxt)};
                return finish(kb.getMinValue().getZExtValue(), kb.getMaxValue().getZExtValue());
            };

            auto compute_granule_range = [&](::llvm::Value* g, ::llvm::Instruction* cxt,
                                             ::std::uint64_t& g_lo, ::std::uint64_t& g_hi) -> bool
            {
                return compute_u_range(compute_u_range, g, cxt, 0u, g_lo, g_hi);
            };

            auto compute_eff_granule_range = [&](::llvm::Value* eff, ::std::uint64_t extra_off, ::llvm::Instruction* cxt,
                                                 ::std::uint64_t& g_lo, ::std::uint64_t& g_hi) -> bool
            {
                ::std::uint64_t elo{}, ehi{};
                if(!compute_u_range(compute_u_range, eff, cxt, 0u, elo, ehi) || ehi > UINT64_MAX - extra_off)
                { return false; }
                g_lo = (elo + extra_off) >> 4u;
                g_hi = (ehi + extra_off) >> 4u;
                return true;
            };

            // Upper bound on (x & ((1 << s) - 1)), used to prove add(x, y) cannot carry into bit s.
            auto low_bits_upper_bound = [&](auto& self, ::llvm::Value* x, unsigned s,
                                            ::llvm::Instruction* cxt, unsigned depth) -> ::std::uint64_t
            {
                ::std::uint64_t const low_mask{(UINT64_C(1) << s) - 1u};
                if(!x || !x->getType()->isIntegerTy() || depth > 6u) { return low_mask; }
                if(auto* const ci{::llvm::dyn_cast<::llvm::ConstantInt>(x)})
                { return ci->getZExtValue() & low_mask; }
                if(s == 60u)
                {
                    if(auto const* call{::llvm::dyn_cast<::llvm::CallInst>(x)};
                       call && (call->getMetadata("uwvm.memtag.private.span") != nullptr ||
                                call->getMetadata("uwvm.memtag.nonzero_tag") != nullptr))
                    { return 0x0000ffffffffffffULL; }
                }
                ::llvm::Value* a{}; ::llvm::Value* b{};
                if(match(x, m_Or(m_Value(a), m_Value(b))))
                {
                    auto is_hi_only = [&](::llvm::Value* hv) -> bool
                    {
                        ::llvm::ConstantInt* shc{}; ::llvm::Value* tmp{};
                        if(match(hv, m_Shl(m_Value(tmp), m_ConstantInt(shc))) && shc->getZExtValue() >= s)
                        { return true; }
                        ::llvm::ConstantInt* hmc{};
                        if(match(hv, m_c_And(m_Value(tmp), m_ConstantInt(hmc))) && (hmc->getZExtValue() & low_mask) == 0u)
                        { return true; }
                        return false;
                    };
                    if(is_hi_only(b)) { return self(self, a, s, cxt, depth + 1u); }
                    if(is_hi_only(a)) { return self(self, b, s, cxt, depth + 1u); }
                }
                if(match(x, m_Add(m_Value(a), m_Value(b))))
                {
                    auto const la{self(self, a, s, cxt, depth + 1u)};
                    auto const lb{self(self, b, s, cxt, depth + 1u)};
                    if(la <= low_mask && lb <= low_mask - la) { return la + lb; }
                }
                ::std::uint64_t rlo{}, rhi{};
                if(compute_u_range(compute_u_range, x, cxt, 2u, rlo, rhi) && rhi <= low_mask)
                { return rhi; }
                auto const kb{safe_known_bits(x, cxt)};
                return kb.getMaxValue().getZExtValue() & low_mask;
            };

            struct tag_key
            {
                ::llvm::Value* root{};
                unsigned shift{};
                bool operator==(tag_key const&) const = default;
            };

            auto canonical_tag_from_raw = [&](::llvm::Value* inner, unsigned s, ::llvm::Instruction* cxt = nullptr) -> tag_key
            {
                if(!inner || (s != 60u && s != 56u && s != 28u)) { return {inner, 0u}; }
                ::std::uint64_t const low_mask{(UINT64_C(1) << s) - 1u};
                ::std::uint64_t const hi_mask{s == 60u ? 0xf000000000000000ULL :
                    (s == 56u ? 0x0f00000000000000ULL : 0xf0000000ULL)};
                for(unsigned depth{}; depth != 8u && inner != nullptr; ++depth)
                {
                    ::llvm::Value* a{}; ::llvm::Value* b{};
                    ::llvm::ConstantInt* mask_ci{};
                    if(match(inner, m_c_And(m_Value(a), m_ConstantInt(mask_ci))) &&
                       (mask_ci->getZExtValue() & hi_mask) == hi_mask)
                    { inner = a; continue; }
                    if(match(inner, m_Add(m_Value(a), m_Value(b))))
                    {
                        auto try_peel_add = [&](::llvm::Value* base, ::llvm::Value* off) -> bool
                        {
                            ::std::uint64_t olo{}, ohi{};
                            if(!compute_u_range(compute_u_range, off, cxt, 0u, olo, ohi) || ohi > low_mask)
                            { return false; }
                            auto const blo_hi{low_bits_upper_bound(low_bits_upper_bound, base, s, cxt, 0u)};
                            if(blo_hi <= low_mask - ohi) { inner = base; return true; }
                            return false;
                        };
                        if(try_peel_add(a, b) || try_peel_add(b, a)) { continue; }
                    }
                    if(match(inner, m_Or(m_Value(a), m_Value(b))))
                    {
                        auto try_peel_or_low = [&](::llvm::Value* hi_side, ::llvm::Value* lo_side) -> bool
                        {
                            ::std::uint64_t llo{}, lhi{};
                            if(compute_u_range(compute_u_range, lo_side, cxt, 0u, llo, lhi) && lhi <= low_mask)
                            { inner = hi_side; return true; }
                            return false;
                        };
                        if(try_peel_or_low(a, b) || try_peel_or_low(b, a)) { continue; }
                    }
                    ::llvm::Value* sh_arg{}; ::llvm::ConstantInt* sh1{};
                    if(match(inner, m_Shl(m_Value(sh_arg), m_ConstantInt(sh1))) && sh1->getZExtValue() == s)
                    {
                        ::llvm::Value* s2{}; ::llvm::ConstantInt* m2{};
                        if(match(sh_arg, m_c_And(m_Value(s2), m_ConstantInt(m2))) && m2->getZExtValue() == 15u)
                        { sh_arg = s2; }
                        ::llvm::ConstantInt* sh2{};
                        if(match(sh_arg, m_LShr(m_Value(s2), m_ConstantInt(sh2))) && sh2->getZExtValue() == s)
                        { inner = s2; continue; }
                        if(auto* const ze{::llvm::dyn_cast<::llvm::ZExtInst>(sh_arg)})
                        {
                            if(auto* const li{::llvm::dyn_cast<::llvm::LoadInst>(ze->getOperand(0))};
                               li && li->getType()->isIntegerTy(8u) &&
                               (li->getMetadata("uwvm.memtag.load.tag") != nullptr ||
                                tbaa_name(*li) == "uwvm.tbaa.memtag_shadow"))
                            { return {li, 0u}; }
                        }
                    }
                    break;
                }
                return {inner, s};
            };

            auto canonical_tag = [&](::llvm::Value* v, ::llvm::Instruction* cxt = nullptr) -> tag_key
            {
                if(!v) { return {}; }
                // Strip optional (& 15) on i8/i64 tag
                ::llvm::Value* inner{};
                ::llvm::ConstantInt* mask{};
                if(match(v, m_c_And(m_Value(inner), m_ConstantInt(mask))) && mask->getZExtValue() == 15u)
                { v = inner; }
                if(auto* tr{::llvm::dyn_cast<::llvm::TruncInst>(v)}) { v = tr->getOperand(0); }
                if(match(v, m_c_And(m_Value(inner), m_ConstantInt(mask))) && mask->getZExtValue() == 15u)
                { v = inner; }
                ::llvm::ConstantInt* sh{};
                if(match(v, m_LShr(m_Value(inner), m_ConstantInt(sh))))
                {
                    auto const s{static_cast<unsigned>(sh->getLimitedValue())};
                    if(s == 60u || s == 56u || s == 28u) { return canonical_tag_from_raw(inner, s, cxt); }
                }
                return {v, 0u};
            };

            auto is_nonzero_tag = [](tag_key const& tk) -> bool
            {
                if((tk.shift != 60u && tk.shift != 56u) || !tk.root) { return false; }
                auto const* ci{::llvm::dyn_cast<::llvm::CallInst>(tk.root)};
                return ci && ci->getMetadata("uwvm.memtag.nonzero_tag") != nullptr;
            };

            struct decomposed_granule
            {
                bool is_shifted{};
                ::llvm::Value* canon_base{};
                ::std::uint64_t granule_off{};
                bool has_exact_byte{};
                ::llvm::Value* byte_base{};
                ::std::int64_t byte_off{};
            };

            constexpr ::std::int64_t adm16_signed_off_limit{INT64_C(1) << 39};

            auto decompose_granule = [&](::llvm::Value* g, ::llvm::Instruction* cxt, ::llvm::Value* tags) -> decomposed_granule
            {
                decomposed_granule out{};
                ::llvm::Value* cur{g};
                // Strip ZExt/Trunc around granule index if width preserves value.
                if(auto* ze{::llvm::dyn_cast<::llvm::ZExtInst>(cur)}) { cur = ze->getOperand(0); }
                // Peel outer constant granule additions: add(X, k)
                for(unsigned depth{}; depth != 4u; ++depth)
                {
                    ::llvm::Value* x{};
                    ::llvm::ConstantInt* k{};
                    if(match(cur, m_c_Add(m_Value(x), m_ConstantInt(k))))
                    {
                        auto const kv{k->getZExtValue()};
                        if(kv < (UINT64_C(1) << 40))
                        {
                            auto const kb{safe_known_bits(x, cxt)};
                            if(kb.countMinLeadingZeros() >= 1u)
                            {
                                out.granule_off += kv;
                                cur = x;
                                continue;
                            }
                        }
                    }
                    break;
                }
                if(auto* ze{::llvm::dyn_cast<::llvm::ZExtInst>(cur)}) { cur = ze->getOperand(0); }
                ::llvm::Value* addr{};
                ::llvm::ConstantInt* sh{};
                ::std::uint64_t unwrapped_sh_mask{};
                {
                    ::llvm::Value* and_a{};
                    ::llvm::ConstantInt* and_ci{};
                    if(match(cur, m_c_And(m_Value(and_a), m_ConstantInt(and_ci))))
                    {
                        auto const shm{and_ci->getZExtValue()};
                        if((shm == UINT64_C(0x00000fffffffffff) ||
                            shm == UINT64_C(0x000fffffffffffff) ||
                            shm == UINT64_C(0x00ffffffffffffff)) &&
                           match(and_a, m_LShr(m_Value(addr), m_ConstantInt(sh))) && sh->equalsInt(4u))
                        {
                            unwrapped_sh_mask = (shm << 4u) | UINT64_C(0xf);
                        }
                        else { addr = nullptr; }
                    }
                    else if(!(match(cur, m_LShr(m_Value(addr), m_ConstantInt(sh))) && sh->equalsInt(4u)))
                    {
                        addr = nullptr;
                    }
                }
                if(addr != nullptr)
                {
                    out.is_shifted = true;
                    auto const max_b{shadow_max_bytes(tags)};
                    bool const adm16_no_wrap{max_b > 0u && max_b <= (UINT64_C(1) << 47)};
                    // Peel outer add/or constant displacement + optional ADM16 mask48(add(B, C1)).
                    ::llvm::Value* base_v{addr};
                    ::std::int64_t total_off{};
                    bool saw_offset{};
                    bool all_disjoint_or{true};
                    bool used_mask48{};
                    if(unwrapped_sh_mask == UINT64_C(0x0000ffffffffffff) && adm16_no_wrap)
                    {
                        ::llvm::Value* b{};
                        ::llvm::ConstantInt* c{};
                        if(match(base_v, m_c_Add(m_Value(b), m_ConstantInt(c))) && c->getBitWidth() == 64u)
                        {
                            auto const sc{c->getSExtValue()};
                            if(sc > -adm16_signed_off_limit && sc < adm16_signed_off_limit)
                            {
                                total_off += sc;
                                base_v = b;
                                saw_offset = true;
                                all_disjoint_or = false;
                                used_mask48 = true;
                            }
                        }
                    }
                    if(unwrapped_sh_mask == 0u || used_mask48)
                    {
                    for(unsigned depth{}; depth != 2u; ++depth)
                    {
                        ::llvm::Value* b{};
                        ::llvm::ConstantInt* c{};
                        if(match(base_v, m_c_Add(m_Value(b), m_ConstantInt(c))) &&
                           c->getZExtValue() < static_cast<::std::uint64_t>(adm16_signed_off_limit))
                        {
                            auto const kb{safe_known_bits(b, cxt)};
                            auto const sc{static_cast<::std::int64_t>(c->getZExtValue())};
                            if(kb.countMinLeadingZeros() >= 2u &&
                               total_off + sc > -adm16_signed_off_limit && total_off + sc < adm16_signed_off_limit)
                            {
                                total_off += sc;
                                base_v = b;
                                saw_offset = true;
                                all_disjoint_or = false;
                                continue;
                            }
                        }
                        else if(match(base_v, m_c_Or(m_Value(b), m_ConstantInt(c))) &&
                                c->getZExtValue() < static_cast<::std::uint64_t>(adm16_signed_off_limit))
                        {
                            auto const kb{safe_known_bits(b, cxt)};
                            auto const sc{static_cast<::std::int64_t>(c->getZExtValue())};
                            if(kb.countMinLeadingZeros() >= 2u &&
                               (kb.Zero.getZExtValue() & c->getZExtValue()) == c->getZExtValue() &&
                               total_off + sc > -adm16_signed_off_limit && total_off + sc < adm16_signed_off_limit)
                            {
                                total_off += sc;
                                base_v = b;
                                saw_offset = true;
                                continue;
                            }
                        }
                        // Peel ADM16 48-bit masked pointer arithmetic: and(add(B, C1), 0x0000ffffffffffff)
                        // Signed C1 in (-2^39, +2^39) is 100% sound because max_bytes <= 2^47 precludes carry=-1.
                        ::llvm::Value* masked_inner{};
                        ::llvm::ConstantInt* mask_ci{};
                        if(adm16_no_wrap && !used_mask48 &&
                           match(base_v, m_c_And(m_Value(masked_inner), m_ConstantInt(mask_ci))) &&
                           is_exact_low_mask(masked_inner, mask_ci->getZExtValue(), UINT64_C(0x0000ffffffffffff),
                                             cxt ? cxt : ::llvm::dyn_cast<::llvm::Instruction>(base_v)))
                        {
                            if(match(masked_inner, m_c_Add(m_Value(b), m_ConstantInt(c))) &&
                               c->getBitWidth() == 64u)
                            {
                                auto const sc{c->getSExtValue()};
                                if(sc > -adm16_signed_off_limit && sc < adm16_signed_off_limit &&
                                   total_off + sc > -adm16_signed_off_limit && total_off + sc < adm16_signed_off_limit)
                                {
                                    total_off += sc;
                                    base_v = b;
                                    saw_offset = true;
                                    all_disjoint_or = false;
                                    used_mask48 = true;
                                    continue;
                                }
                            }
                        }
                        break;
                    }
                    }
                    if(saw_offset)
                    {
                        auto* const root_b{canonical_addr_root(base_v, cxt)};
                        if(out.granule_off == 0u)
                        {
                            out.has_exact_byte = true;
                            out.byte_base = root_b;
                            out.byte_off = total_off;
                        }
                        if(total_off >= 0)
                        {
                            auto const uoff{static_cast<::std::uint64_t>(total_off)};
                            bool no_carry{all_disjoint_or};
                            if(!no_carry)
                            {
                                auto const kb{safe_known_bits(base_v, cxt)};
                                auto const low_max{kb.getMaxValue().getZExtValue() & 15u};
                                no_carry = (low_max + (uoff & 15u)) < 16u;
                            }
                            if(no_carry)
                            {
                                out.canon_base = root_b;
                                out.granule_off += (uoff >> 4u);
                                return out;
                            }
                        }
                    }
                    // Unpeeled lshr(addr, 4)
                    out.canon_base = canonical_addr_root(addr, cxt);
                    if(unwrapped_sh_mask == 0u && out.granule_off == 0u && !out.has_exact_byte)
                    {
                        auto const kb{safe_known_bits(addr, cxt)};
                        if(kb.countMinLeadingZeros() >= 2u)
                        {
                            out.has_exact_byte = true;
                            out.byte_base = out.canon_base;
                            out.byte_off = 0;
                        }
                    }
                    return out;
                }
                out.is_shifted = false;
                out.canon_base = cur;
                return out;
            };

            auto decompose_effective_byte = [&](::llvm::Value* eff, ::std::uint64_t extra_off,
                                                ::llvm::Instruction* cxt, ::llvm::Value* tags) -> decomposed_granule
            {
                decomposed_granule out{};
                out.is_shifted = true;
                auto const max_b{shadow_max_bytes(tags)};
                bool const adm16_no_wrap{max_b > 0u && max_b <= (UINT64_C(1) << 47)};
                ::llvm::Value* base_v{eff};
                ::std::int64_t total_off{static_cast<::std::int64_t>(extra_off)};
                bool saw_offset{extra_off != 0u};
                bool all_disjoint_or{extra_off == 0u};
                bool used_mask48{};
                for(unsigned depth{}; depth != 2u; ++depth)
                {
                    ::llvm::Value* b{};
                    ::llvm::ConstantInt* c{};
                    if(match(base_v, m_c_Add(m_Value(b), m_ConstantInt(c))) &&
                       c->getZExtValue() < static_cast<::std::uint64_t>(adm16_signed_off_limit))
                    {
                        auto const kb{safe_known_bits(b, cxt)};
                        auto const sc{static_cast<::std::int64_t>(c->getZExtValue())};
                        if(kb.countMinLeadingZeros() >= 2u &&
                           total_off + sc > -adm16_signed_off_limit && total_off + sc < adm16_signed_off_limit)
                        {
                            total_off += sc;
                            base_v = b;
                            saw_offset = true;
                            all_disjoint_or = false;
                            continue;
                        }
                    }
                    else if(match(base_v, m_c_Or(m_Value(b), m_ConstantInt(c))) &&
                            c->getZExtValue() < static_cast<::std::uint64_t>(adm16_signed_off_limit))
                    {
                        auto const kb{safe_known_bits(b, cxt)};
                        auto const sc{static_cast<::std::int64_t>(c->getZExtValue())};
                        if(kb.countMinLeadingZeros() >= 2u &&
                           (kb.Zero.getZExtValue() & c->getZExtValue()) == c->getZExtValue() &&
                           total_off + sc > -adm16_signed_off_limit && total_off + sc < adm16_signed_off_limit)
                        {
                            total_off += sc;
                            base_v = b;
                            saw_offset = true;
                            continue;
                        }
                    }
                    ::llvm::Value* masked_inner{};
                    ::llvm::ConstantInt* mask_ci{};
                    if(adm16_no_wrap && !used_mask48 &&
                       match(base_v, m_c_And(m_Value(masked_inner), m_ConstantInt(mask_ci))) &&
                       is_exact_low_mask(masked_inner, mask_ci->getZExtValue(), UINT64_C(0x0000ffffffffffff),
                                         cxt ? cxt : ::llvm::dyn_cast<::llvm::Instruction>(base_v)))
                    {
                        if(match(masked_inner, m_c_Add(m_Value(b), m_ConstantInt(c))) &&
                           c->getBitWidth() == 64u)
                        {
                            auto const sc{c->getSExtValue()};
                            if(sc > -adm16_signed_off_limit && sc < adm16_signed_off_limit &&
                               total_off + sc > -adm16_signed_off_limit && total_off + sc < adm16_signed_off_limit)
                            {
                                total_off += sc;
                                base_v = b;
                                saw_offset = true;
                                all_disjoint_or = false;
                                used_mask48 = true;
                                continue;
                            }
                        }
                    }
                    break;
                }
                if(saw_offset)
                {
                    auto* const root_b{canonical_addr_root(base_v, cxt)};
                    out.has_exact_byte = true;
                    out.byte_base = root_b;
                    out.byte_off = total_off;
                    if(total_off >= 0)
                    {
                        auto const uoff{static_cast<::std::uint64_t>(total_off)};
                        bool no_carry{all_disjoint_or};
                        if(!no_carry)
                        {
                            auto const kb{safe_known_bits(base_v, cxt)};
                            auto const low_max{kb.getMaxValue().getZExtValue() & 15u};
                            no_carry = (low_max + (uoff & 15u)) < 16u;
                        }
                        if(no_carry)
                        {
                            out.canon_base = root_b;
                            out.granule_off = uoff >> 4u;
                            return out;
                        }
                    }
                }
                if(extra_off == 0u)
                {
                    out.canon_base = canonical_addr_root(eff, cxt);
                    if(!out.has_exact_byte)
                    {
                        auto const kb{safe_known_bits(eff, cxt)};
                        if(kb.countMinLeadingZeros() >= 2u)
                        {
                            out.has_exact_byte = true;
                            out.byte_base = out.canon_base;
                            out.byte_off = 0;
                        }
                    }
                }
                else
                {
                    out.is_shifted = false;
                    out.canon_base = nullptr;
                }
                return out;
            };

            // On ADM16 memories with max_bytes <= 2^47, any two bounds-checked
            // accesses ((B + c1) & mask48) < 2^47 and ((B + c2) & mask48) < 2^47
            // for signed c1, c2 in (-2^39, +2^39) have identical carry out of bit 47
            // (carry=-1 traps in bounds check), hence identical top-4-bit tag.
            auto canonical_tag_for_access = [&](tag_key tk, decomposed_granule const& d,
                                                ::llvm::Value* tags, ::llvm::Instruction* cxt = nullptr) -> tag_key
            {
                if((tk.shift != 60u && tk.shift != 56u) || !tk.root) { return tk; }
                auto const max_b{shadow_max_bytes(tags)};
                bool const adm16_no_wrap{max_b > 0u && max_b <= (UINT64_C(1) << 47)};
                ::llvm::Value* cur{tk.root};
                for(unsigned depth{}; depth != 2u; ++depth)
                {
                    ::llvm::Value* b{};
                    ::llvm::ConstantInt* c{};
                    if(match(cur, m_c_Or(m_Value(b), m_ConstantInt(c))) &&
                       c->getZExtValue() < (UINT64_C(1) << 40))
                    { cur = b; continue; }
                    break;
                }
                ::llvm::Value* best{cur};
                if(adm16_no_wrap)
                {
                    ::llvm::Value* cand{cur};
                    ::std::int64_t total_c{};
                    for(unsigned depth{}; depth != 2u; ++depth)
                    {
                        ::llvm::Value* b{};
                        ::llvm::ConstantInt* c{};
                        if(match(cand, m_c_Add(m_Value(b), m_ConstantInt(c))) && c->getBitWidth() == 64u)
                        {
                            auto const sc{c->getSExtValue()};
                            if(sc > -adm16_signed_off_limit && sc < adm16_signed_off_limit &&
                               total_c + sc > -adm16_signed_off_limit && total_c + sc < adm16_signed_off_limit)
                            {
                                total_c += sc;
                                cand = b;
                                auto* const root_b{canonical_addr_root(cand, cxt)};
                                bool const ok_byte{d.has_exact_byte && d.byte_base == root_b &&
                                    d.byte_off >= total_c && (d.byte_off - total_c) < adm16_signed_off_limit};
                                bool const ok_gran{total_c >= 0 && d.is_shifted && d.canon_base == root_b &&
                                    (d.granule_off << 4u) >= static_cast<::std::uint64_t>(total_c)};
                                if(ok_byte || ok_gran)
                                {
                                    best = cand;
                                }
                                continue;
                            }
                        }
                        break;
                    }
                }
                return best != tk.root ? canonical_tag_from_raw(best, tk.shift, cxt) : tk;
            };

            struct parsed_outlined_check
            {
                bool is_two{};
                unsigned tstart{};
                ::llvm::Value* raw{};
                ::llvm::Value* eff{};
                ::std::uint64_t size_m1{};
                ::llvm::Value* tags{};
                ::llvm::Function* chk1_peer{};
            };

            auto parse_outlined_check = [&](::llvm::CallInst* ci, parsed_outlined_check& out) -> bool
            {
                if(!ci) { return false; }
                auto* callee{ci->getCalledFunction()};
                if(!callee) { return false; }
                bool const is1{callee->hasFnAttribute("uwvm.memtag.outlined_chk1")};
                bool const is2{!is1 && callee->hasFnAttribute("uwvm.memtag.outlined_chk2")};
                if(!is1 && !is2) { return false; }
                if((is1 && ci->arg_size() != 3u) || (is2 && ci->arg_size() != 4u)) { return false; }
                auto const ts_str{callee->getFnAttribute("uwvm.memtag.outlined_tstart").getValueAsString()};
                unsigned const tstart{ts_str == "60" ? 60u : (ts_str == "56" ? 56u : (ts_str == "28" ? 28u : 0u))};
                if(tstart == 0u) { return false; }
                ::std::uint64_t sz_m1{};
                ::llvm::Function* peer{};
                if(is2)
                {
                    auto* const sz_ci{::llvm::dyn_cast<::llvm::ConstantInt>(ci->getArgOperand(2u))};
                    if(!sz_ci || sz_ci->getZExtValue() > 15u) { return false; }
                    sz_m1 = sz_ci->getZExtValue();
                    if(callee->hasFnAttribute("uwvm.memtag.outlined_chk1_name"))
                    {
                        peer = function.getParent()->getFunction(
                            callee->getFnAttribute("uwvm.memtag.outlined_chk1_name").getValueAsString());
                    }
                }
                out = {is2, tstart, ci->getArgOperand(0u), ci->getArgOperand(1u), sz_m1,
                       canonical_shadow_key(ci->getArgOperand(is2 ? 3u : 2u)), peer};
                return true;
            };

            auto shadow_memory_index = [&](::llvm::Value* tags) -> ::std::int64_t
            {
                if(auto const* d{find_shadow_desc(tags)}) { return d->mem_idx; }
                auto const* gv{::llvm::dyn_cast_or_null<::llvm::GlobalVariable>(tags ? tags->stripPointerCasts() : nullptr)};
                if(!gv) { return -1; }
                auto const* md{gv->getMetadata("uwvm.memtag.shadow.memory_index")};
                if(!md || md->getNumOperands() < 1u) { return -1; }
                if(auto const* ci{::llvm::mdconst::dyn_extract<::llvm::ConstantInt>(md->getOperand(0))})
                { return static_cast<::std::int64_t>(ci->getZExtValue()); }
                return -1;
            };

            struct check_load_entry
            {
                ::llvm::LoadInst* load{};
                ::llvm::Value* tags{};
                ::llvm::Value* granule_idx{};
                ::llvm::Value* expected_val{};
                tag_key tag{};
            };

            struct parsed_check
            {
                ::llvm::ICmpInst* cmp{};
                ::llvm::BranchInst* br{};
                ::llvm::BasicBlock* good_bb{};
                bool eq_is_good{};
                unsigned load_count{};
                check_load_entry loads[2]{};
            };

            auto parse_block_check = [&](::llvm::BasicBlock& bb) -> parsed_check
            {
                auto* br{::llvm::dyn_cast<::llvm::BranchInst>(bb.getTerminator())};
                if(!br || !br->isConditional() || br->getSuccessor(0) == br->getSuccessor(1)) { return {}; }
                auto* cmp{::llvm::dyn_cast<::llvm::ICmpInst>(br->getCondition())};
                if(!cmp || !cmp->isEquality()) { return {}; }
                auto const eq_is_good{cmp->getPredicate() == ::llvm::ICmpInst::ICMP_EQ};
                auto* good_bb{eq_is_good ? br->getSuccessor(0) : br->getSuccessor(1)};

                auto extract_load_entry = [&](::llvm::Value* maybe_load, ::llvm::Value* expected, check_load_entry& out) -> bool
                {
                    auto* load{::llvm::dyn_cast_or_null<::llvm::LoadInst>(maybe_load)};
                    if(!load || load->getParent() != &bb || load->isAtomic() || load->isVolatile() ||
                       !load->getType()->isIntegerTy(8u) ||
                       load->getMetadata("uwvm.memtag.load.tag") != nullptr ||
                       tbaa_name(*load) != "uwvm.tbaa.memtag_shadow")
                    { return false; }
                    for(auto it{load->getIterator()}; &*it != br; ++it)
                    {
                        if(&*it != load && may_clobber_shadow(*it)) { return false; }
                    }
                    ::llvm::Value* tags_key{};
                    ::llvm::Value* g_idx{};
                    if(!extract_shadow_gep(load->getPointerOperand(), tags_key, g_idx)) { return false; }
                    out = {load, tags_key, g_idx, expected, canonical_tag(expected, load)};
                    return true;
                };

                auto* op0{cmp->getOperand(0)};
                auto* op1{cmp->getOperand(1)};
                // Form 1: single-granule icmp eq/ne(load, expected)
                check_load_entry single{};
                if(extract_load_entry(op0, op1, single) || extract_load_entry(op1, op0, single))
                {
                    parsed_check res{cmp, br, good_bb, eq_is_good, 1u, {single, {}}};
                    return res;
                }
                // Form 2: two-granule icmp eq/ne(or(xor(l1, tag), xor(l2, tag)), 0)
                // (Only full 0xff mask without truncation so both loads must equal tag.)
                auto* zero_ci{::llvm::dyn_cast<::llvm::ConstantInt>(op1)};
                ::llvm::Value* expr{op0};
                if(!zero_ci || !zero_ci->isZero())
                {
                    zero_ci = ::llvm::dyn_cast<::llvm::ConstantInt>(op0);
                    expr = op1;
                }
                if(zero_ci && zero_ci->isZero())
                {
                    ::llvm::Value* lhs{};
                    ::llvm::Value* rhs{};
                    if(match(expr, m_Or(m_Value(lhs), m_Value(rhs))))
                    {
                        ::llvm::Value* a0{}; ::llvm::Value* a1{};
                        ::llvm::Value* b0{}; ::llvm::Value* b1{};
                        if(match(lhs, m_Xor(m_Value(a0), m_Value(a1))) &&
                           match(rhs, m_Xor(m_Value(b0), m_Value(b1))))
                        {
                            check_load_entry e0{}, e1{};
                            bool const ok0{extract_load_entry(a0, a1, e0) || extract_load_entry(a1, a0, e0)};
                            bool const ok1{extract_load_entry(b0, b1, e1) || extract_load_entry(b1, b0, e1)};
                            if(ok0 && ok1 && e0.load != e1.load)
                            {
                                return {cmp, br, good_bb, eq_is_good, 2u, {e0, e1}};
                            }
                        }
                    }
                }
                return {};
            };

            struct proven_granule
            {
                ::llvm::Value* tags{};
                bool is_shifted{};
                ::llvm::Value* canon_base{};
                ::std::uint64_t granule_off{};
                tag_key tag{};
                bool operator==(proven_granule const&) const = default;
            };
            struct proven_span
            {
                ::std::int64_t memory_index{-1};
                ::llvm::Value* base_root1{};
                ::llvm::Value* base_root2{};
                ::std::uint64_t span_bytes{};
                tag_key tag{};
                bool operator==(proven_span const&) const = default;
            };
            struct proven_byte_point
            {
                ::llvm::Value* tags{};
                ::llvm::Value* byte_base{};
                ::std::int64_t byte_off{};
                tag_key tag{};
                bool operator==(proven_byte_point const&) const = default;
            };
            struct proven_range
            {
                ::llvm::Value* tags{};
                ::llvm::Value* byte_base{};
                ::std::int64_t lo{};
                ::std::int64_t hi{};
                tag_key tag{};
                bool operator==(proven_range const&) const = default;
            };
            struct proven_perm_tag
            {
                ::llvm::Value* tags{};
                ::std::uint64_t first_g{};
                ::std::uint64_t last_g{};
                tag_key tag{};
                bool operator==(proven_perm_tag const&) const = default;
            };

            struct fact_state
            {
                bool initialized{};
                bool lease_zero{};
                ::llvm::SmallVector<proven_granule, 16> granules{};
                ::llvm::SmallVector<proven_span, 8> spans{};
                ::llvm::SmallVector<proven_byte_point, 16> points{};
                ::llvm::SmallVector<proven_range, 8> ranges{};
                // Permanent static global tags cannot be modified by any runtime
                // operation, so perm_tags survives st.clear() across calls/releases.
                ::llvm::SmallVector<proven_perm_tag, 16> perm_tags{};

                void clear()
                {
                    granules.clear();
                    spans.clear();
                    points.clear();
                    ranges.clear();
                }
                bool operator==(fact_state const&) const = default;
                void intersect_with(fact_state const& other)
                {
                    if(!initialized)
                    {
                        *this = other;
                        initialized = true;
                        return;
                    }
                    if(lease_zero && other.lease_zero) { return; }
                    if(lease_zero)
                    {
                        *this = other;
                        initialized = true;
                        return;
                    }
                    if(other.lease_zero) { return; }
                    auto filter = [](auto& dst, auto const& src)
                    {
                        dst.erase(::std::remove_if(dst.begin(), dst.end(),
                            [&](auto const& item) { return !::llvm::is_contained(src, item); }),
                            dst.end());
                    };
                    filter(granules, other.granules);
                    filter(spans, other.spans);
                    filter(points, other.points);
                    filter(ranges, other.ranges);
                    filter(perm_tags, other.perm_tags);
                }
                void prune_non_dominating(::llvm::BasicBlock* bb, ::llvm::DominatorTree const& dom)
                {
                    auto ok = [&](::llvm::Value* v) -> bool
                    {
                        if(!v) { return true; }
                        auto* inst{::llvm::dyn_cast<::llvm::Instruction>(v)};
                        return !inst || dom.properlyDominates(inst->getParent(), bb);
                    };
                    granules.erase(::std::remove_if(granules.begin(), granules.end(),
                        [&](proven_granule const& g) { return !ok(g.tags) || !ok(g.canon_base) || !ok(g.tag.root); }),
                        granules.end());
                    spans.erase(::std::remove_if(spans.begin(), spans.end(),
                        [&](proven_span const& s) { return !ok(s.base_root1) || !ok(s.base_root2) || !ok(s.tag.root); }),
                        spans.end());
                    points.erase(::std::remove_if(points.begin(), points.end(),
                        [&](proven_byte_point const& p) { return !ok(p.tags) || !ok(p.byte_base) || !ok(p.tag.root); }),
                        points.end());
                    ranges.erase(::std::remove_if(ranges.begin(), ranges.end(),
                        [&](proven_range const& r) { return !ok(r.tags) || !ok(r.byte_base) || !ok(r.tag.root); }),
                        ranges.end());
                    perm_tags.erase(::std::remove_if(perm_tags.begin(), perm_tags.end(),
                        [&](proven_perm_tag const& p) { return !ok(p.tags) || !ok(p.tag.root); }),
                        perm_tags.end());
                }
                void add_granule(proven_granule const& g)
                {
                    if(g.canon_base && granules.size() < 64u && !::llvm::is_contained(granules, g))
                    { granules.push_back(g); }
                }
                void add_span(proven_span const& s)
                {
                    if(spans.size() < 16u && !::llvm::is_contained(spans, s))
                    { spans.push_back(s); }
                }
                void add_perm_tag(proven_perm_tag const& p)
                {
                    if(p.tags && p.tag.root && perm_tags.size() < 32u && !::llvm::is_contained(perm_tags, p))
                    { perm_tags.push_back(p); }
                }
                void add_byte_point(proven_byte_point const& pt)
                {
                    // Merge with any existing proven_byte_point or proven_range within 15 bytes:
                    // every byte between them lies in one of the already-checked granules!
                    ::std::int64_t merged_lo{pt.byte_off};
                    ::std::int64_t merged_hi{pt.byte_off};
                    bool made_range{};
                    for(auto const& prev : points)
                    {
                        if(prev.tags == pt.tags && prev.byte_base == pt.byte_base && prev.tag == pt.tag)
                        {
                            auto const lo{::std::min(prev.byte_off, pt.byte_off)};
                            auto const hi{::std::max(prev.byte_off, pt.byte_off)};
                            if(hi > lo && hi - lo <= 15)
                            {
                                if(!made_range) { merged_lo = lo; merged_hi = hi; made_range = true; }
                                else { merged_lo = ::std::min(merged_lo, lo); merged_hi = ::std::max(merged_hi, hi); }
                            }
                        }
                    }
                    for(auto const& r : ranges)
                    {
                        if(r.tags == pt.tags && r.byte_base == pt.byte_base && r.tag == pt.tag &&
                           pt.byte_off + 15 >= r.lo && r.hi + 15 >= pt.byte_off)
                        {
                            if(!made_range) { merged_lo = ::std::min(r.lo, pt.byte_off); merged_hi = ::std::max(r.hi, pt.byte_off); made_range = true; }
                            else { merged_lo = ::std::min(merged_lo, r.lo); merged_hi = ::std::max(merged_hi, r.hi); }
                        }
                    }
                    if(made_range)
                    {
                        bool expanded{true};
                        while(expanded)
                        {
                            expanded = false;
                            for(auto const& r : ranges)
                            {
                                if(r.tags == pt.tags && r.byte_base == pt.byte_base && r.tag == pt.tag &&
                                   merged_hi + 15 >= r.lo && r.hi + 15 >= merged_lo)
                                {
                                    auto const nlo{::std::min(merged_lo, r.lo)};
                                    auto const nhi{::std::max(merged_hi, r.hi)};
                                    if(nlo < merged_lo || nhi > merged_hi)
                                    { merged_lo = nlo; merged_hi = nhi; expanded = true; }
                                }
                            }
                        }
                        ranges.erase(::std::remove_if(ranges.begin(), ranges.end(), [&](proven_range const& r)
                        {
                            return r.tags == pt.tags && r.byte_base == pt.byte_base && r.tag == pt.tag &&
                                   merged_hi + 15 >= r.lo && r.hi + 15 >= merged_lo;
                        }), ranges.end());
                        if(ranges.size() < 16u)
                        { ranges.push_back({pt.tags, pt.byte_base, merged_lo, merged_hi, pt.tag}); }
                    }
                    if(points.size() < 32u && !::llvm::is_contained(points, pt))
                    { points.push_back(pt); }
                }
                bool proves_perm(::llvm::Value* tags, ::std::uint64_t g_lo, ::std::uint64_t g_hi,
                                 tag_key const& tag) const
                {
                    if(!tags || !tag.root || g_lo > g_hi) { return false; }
                    for(auto const& p : perm_tags)
                    {
                        if(p.tags == tags && p.tag == tag && p.first_g <= g_lo && g_hi <= p.last_g)
                        { return true; }
                    }
                    return false;
                }
                bool proves(::llvm::Value* tags, ::std::int64_t mem_idx,
                            decomposed_granule const& d, tag_key const& tag) const
                {
                    if(lease_zero || !tag.root) { return false; }
                    // 1. Live private claim/store span proof
                    if(mem_idx >= 0)
                    {
                        for(auto const& sp : spans)
                        {
                            if(sp.memory_index != mem_idx || sp.tag != tag) { continue; }
                            if(d.has_exact_byte && d.byte_off >= 0 &&
                               (d.byte_base == sp.base_root1 || d.byte_base == sp.base_root2) &&
                               static_cast<::std::uint64_t>(d.byte_off) < sp.span_bytes)
                            { return true; }
                            if(d.is_shifted && d.canon_base &&
                               (d.canon_base == sp.base_root1 || d.canon_base == sp.base_root2) &&
                               d.granule_off < (sp.span_bytes >> 4u))
                            { return true; }
                        }
                    }
                    // 2. Previously proven shadow granule proof
                    if(d.canon_base)
                    {
                        proven_granule probe{tags, d.is_shifted, d.canon_base, d.granule_off, tag};
                        if(::llvm::is_contained(granules, probe)) { return true; }
                    }
                    // 3. Unaligned 2-granule interval subsumption proof
                    if(d.has_exact_byte)
                    {
                        for(auto const& r : ranges)
                        {
                            if(r.tags == tags && r.byte_base == d.byte_base && r.tag == tag &&
                               d.byte_off >= r.lo && d.byte_off <= r.hi)
                            { return true; }
                        }
                    }
                    return false;
                }
                // Universal 16-byte squeeze single-granule reduction for 2-granule checks [P + c_lo, P + c_hi]
                // with 0 < c_hi - c_lo <= 15 (100% sound for ALL alignments r = P mod 16 in 0..15):
                //   - Forward squeeze: if floor((P + b)/16) == tag for b < c_lo and c_hi <= b + 16,
                //     then floor((P + c_hi)/16) - floor((P + b)/16) in {0, 1}, so floor((P + c_lo)/16)
                //     equals either floor((P + b)/16) (already proven) or floor((P + c_hi)/16) (checked by hi).
                //   - Backward squeeze: if floor((P + b)/16) == tag for b > c_hi and c_lo >= b - 16,
                //     then floor((P + b)/16) - floor((P + c_lo)/16) in {0, 1}, so floor((P + c_hi)/16)
                //     equals either floor((P + b)/16) (already proven) or floor((P + c_lo)/16) (checked by lo).
                bool proves_forward_squeeze(::llvm::Value* tags, decomposed_granule const& d_lo,
                                            decomposed_granule const& d_hi, tag_key const& tag) const
                {
                    if(lease_zero || !tag.root || !d_lo.has_exact_byte || !d_hi.has_exact_byte ||
                       d_lo.byte_base != d_hi.byte_base)
                    { return false; }
                    auto const c_lo{d_lo.byte_off};
                    auto const c_hi{d_hi.byte_off};
                    if(c_hi <= c_lo || c_hi - c_lo > 15) { return false; }
                    for(auto const& pt : points)
                    {
                        if(pt.tags == tags && pt.byte_base == d_lo.byte_base && pt.tag == tag &&
                           pt.byte_off < c_lo && c_hi - pt.byte_off <= 16)
                        { return true; }
                    }
                    for(auto const& r : ranges)
                    {
                        if(r.tags == tags && r.byte_base == d_lo.byte_base && r.tag == tag &&
                           r.lo < c_lo && c_hi <= r.hi + 16)
                        { return true; }
                    }
                    return false;
                }
                bool proves_backward_squeeze(::llvm::Value* tags, decomposed_granule const& d_lo,
                                             decomposed_granule const& d_hi, tag_key const& tag) const
                {
                    if(lease_zero || !tag.root || !d_lo.has_exact_byte || !d_hi.has_exact_byte ||
                       d_lo.byte_base != d_hi.byte_base)
                    { return false; }
                    auto const c_lo{d_lo.byte_off};
                    auto const c_hi{d_hi.byte_off};
                    if(c_hi <= c_lo || c_hi - c_lo > 15) { return false; }
                    for(auto const& pt : points)
                    {
                        if(pt.tags == tags && pt.byte_base == d_lo.byte_base && pt.tag == tag &&
                           c_hi < pt.byte_off && pt.byte_off - c_lo <= 16)
                        { return true; }
                    }
                    for(auto const& r : ranges)
                    {
                        if(r.tags == tags && r.byte_base == d_lo.byte_base && r.tag == tag &&
                           c_hi < r.hi && c_lo >= r.lo - 16)
                        { return true; }
                    }
                    return false;
                }
            };

            auto proves_span_var = [&](fact_state const& st, ::llvm::Value* tags, ::std::int64_t mem_idx,
                                       ::llvm::Value* eff, ::std::uint64_t extra_off,
                                       ::llvm::Instruction* cxt, tag_key const& tag) -> bool
            {
                if(st.lease_zero || st.spans.empty() || mem_idx < 0 || !eff || !tag.root) { return false; }
                auto const max_b{shadow_max_bytes(tags)};
                bool const adm16_no_wrap{max_b > 0u && max_b <= (UINT64_C(1) << 47)};
                ::llvm::Value* cur_v{eff};
                ::llvm::Value* masked_inner{};
                ::llvm::ConstantInt* mask_ci{};
                if(match(cur_v, m_c_And(m_Value(masked_inner), m_ConstantInt(mask_ci))))
                {
                    auto const mv{mask_ci->getZExtValue()};
                    auto* const cur_cxt{cxt ? cxt : ::llvm::dyn_cast<::llvm::Instruction>(cur_v)};
                    if((adm16_no_wrap && is_exact_low_mask(masked_inner, mv, UINT64_C(0x0000ffffffffffff), cur_cxt)) ||
                       is_exact_low_mask(masked_inner, mv, UINT64_C(0x00ffffffffffffff), cur_cxt) ||
                       is_exact_low_mask(masked_inner, mv, UINT64_C(0x0fffffffffffffff), cur_cxt) ||
                       is_exact_low_mask(masked_inner, mv, UINT64_C(0xf0ffffffffffffff), cur_cxt))
                    { cur_v = masked_inner; }
                }
                auto check_base_off = [&](::llvm::Value* base_v, ::llvm::Value* off_v, ::std::uint64_t c_add) -> bool
                {
                    auto* const root{canonical_addr_root(base_v, cxt)};
                    if(!root) { return false; }
                    ::std::uint64_t olo{}, ohi{};
                    if(off_v)
                    {
                        if(!compute_u_range(compute_u_range, off_v, cxt, 0u, olo, ohi)) { return false; }
                    }
                    if(ohi > UINT64_MAX - c_add || (ohi + c_add) > UINT64_MAX - extra_off) { return false; }
                    auto const total_hi{ohi + c_add + extra_off};
                    for(auto const& sp : st.spans)
                    {
                        if(sp.memory_index == mem_idx && sp.tag == tag &&
                           (root == sp.base_root1 || root == sp.base_root2) &&
                           total_hi < sp.span_bytes)
                        { return true; }
                    }
                    return false;
                };
                ::llvm::Value* a{}; ::llvm::Value* b{};
                if(match(cur_v, m_Add(m_Value(a), m_Value(b))))
                {
                    if(check_base_off(a, b, 0u) || check_base_off(b, a, 0u)) { return true; }
                    ::llvm::Value* inner_a{}; ::llvm::ConstantInt* inner_c{};
                    if(match(a, m_c_Add(m_Value(inner_a), m_ConstantInt(inner_c))) &&
                       inner_c->getZExtValue() < static_cast<::std::uint64_t>(adm16_signed_off_limit))
                    {
                        if(check_base_off(inner_a, b, inner_c->getZExtValue())) { return true; }
                    }
                    if(match(b, m_c_Add(m_Value(inner_a), m_ConstantInt(inner_c))) &&
                       inner_c->getZExtValue() < static_cast<::std::uint64_t>(adm16_signed_off_limit))
                    {
                        if(check_base_off(inner_a, a, inner_c->getZExtValue())) { return true; }
                    }
                }
                return false;
            };

            auto apply_instruction = [&](::llvm::Instruction& inst, fact_state& st)
            {
                if(!shared_lease_mode)
                {
                    // Record permanent static-global tag proven by any shadow load inside a permanent extent.
                    if(auto* li{::llvm::dyn_cast<::llvm::LoadInst>(&inst)};
                       li && !li->isAtomic() && !li->isVolatile() && li->getType()->isIntegerTy(8u) &&
                       (li->getMetadata("uwvm.memtag.load.tag") != nullptr ||
                        tbaa_name(*li) == "uwvm.tbaa.memtag_shadow"))
                    {
                        ::llvm::Value* tags_key{};
                        ::llvm::Value* g_idx{};
                        if(extract_shadow_gep(li->getPointerOperand(), tags_key, g_idx))
                        {
                            ::std::uint64_t glo{}, ghi{};
                            if(compute_granule_range(g_idx, li, glo, ghi))
                            {
                                if(auto const* pe{lookup_perm_extent(tags_key, glo, ghi)})
                                {
                                    st.add_perm_tag({tags_key, pe->first_g, pe->last_g, tag_key{li, 0u}});
                                }
                            }
                        }
                    }
                    else if(inst.getMetadata("uwvm.memtag.load.result") != nullptr)
                    {
                        ::llvm::Value* a{}; ::llvm::Value* b{};
                        if(match(&inst, m_Or(m_Value(a), m_Value(b))))
                        {
                            auto try_from_shl = [&](::llvm::Value* hv) -> bool
                            {
                                ::llvm::Value* zarg{}; ::llvm::ConstantInt* shc{};
                                if(match(hv, m_Shl(m_ZExt(m_Value(zarg)), m_ConstantInt(shc))) &&
                                   (shc->equalsInt(60u) || shc->equalsInt(56u) || shc->equalsInt(28u)))
                                {
                                    if(auto* li{::llvm::dyn_cast<::llvm::LoadInst>(zarg)};
                                       li && !li->isAtomic() && !li->isVolatile() && li->getType()->isIntegerTy(8u) &&
                                       (li->getMetadata("uwvm.memtag.load.tag") != nullptr ||
                                        tbaa_name(*li) == "uwvm.tbaa.memtag_shadow"))
                                    {
                                        ::llvm::Value* tags_key{};
                                        ::llvm::Value* g_idx{};
                                        if(extract_shadow_gep(li->getPointerOperand(), tags_key, g_idx))
                                        {
                                            ::std::uint64_t glo{}, ghi{};
                                            if(compute_granule_range(g_idx, li, glo, ghi))
                                            {
                                                if(auto const* pe{lookup_perm_extent(tags_key, glo, ghi)})
                                                {
                                                    auto const s{static_cast<unsigned>(shc->getZExtValue())};
                                                    st.add_perm_tag({tags_key, pe->first_g, pe->last_g, tag_key{&inst, s}});
                                                    return true;
                                                }
                                            }
                                        }
                                    }
                                }
                                return false;
                            };
                            static_cast<void>(try_from_shl(a) || try_from_shl(b));
                        }
                    }
                }
                if(shared_lease_mode)
                {
                    if(auto* ci{::llvm::dyn_cast<::llvm::CallInst>(&inst)})
                    {
                        auto* callee{ci->getCalledFunction()};
                        if(callee && (callee == shared_acq_fn || callee == threaded_enter_fn))
                        {
                            st.clear();
                            st.lease_zero = false;
                            return;
                        }
                        if(callee && (callee == shared_rel_fn || callee == threaded_leave_fn))
                        {
                            st.clear();
                            st.lease_zero = true;
                            return;
                        }
                    }
                    if(auto* si{::llvm::dyn_cast<::llvm::StoreInst>(&inst)};
                       si && is_reader_alloca(si->getPointerOperand()))
                    {
                        st.clear();
                        auto* ci{::llvm::dyn_cast<::llvm::ConstantInt>(si->getValueOperand())};
                        st.lease_zero = (ci && ci->isZero());
                        return;
                    }
                }
                if(auto* ci{::llvm::dyn_cast<::llvm::CallInst>(&inst)})
                {
                    if(ci->getMetadata("uwvm.memtag.private.no_shadow_write") != nullptr) { return; }
                    parsed_outlined_check oc{};
                    if(parse_outlined_check(ci, oc))
                    {
                        if(!st.lease_zero)
                        {
                            auto const base_tag{canonical_tag_from_raw(oc.raw, oc.tstart, ci)};
                            auto const d0{decompose_effective_byte(oc.eff, 0u, ci, oc.tags)};
                            auto const t0{canonical_tag_for_access(base_tag, d0, oc.tags, ci)};
                            st.add_granule({oc.tags, d0.is_shifted, d0.canon_base, d0.granule_off, t0});
                            if(d0.has_exact_byte) { st.add_byte_point({oc.tags, d0.byte_base, d0.byte_off, t0}); }
                            ::std::uint64_t g0lo{}, g0hi{};
                            if(compute_eff_granule_range(oc.eff, 0u, ci, g0lo, g0hi))
                            {
                                if(auto const* pe{lookup_perm_extent(oc.tags, g0lo, g0hi)})
                                { st.add_perm_tag({oc.tags, pe->first_g, pe->last_g, t0}); }
                            }
                            if(oc.is_two)
                            {
                                auto const d1{decompose_effective_byte(oc.eff, oc.size_m1, ci, oc.tags)};
                                auto const t1{canonical_tag_for_access(base_tag, d1, oc.tags, ci)};
                                st.add_granule({oc.tags, d1.is_shifted, d1.canon_base, d1.granule_off, t1});
                                if(d1.has_exact_byte) { st.add_byte_point({oc.tags, d1.byte_base, d1.byte_off, t1}); }
                                ::std::uint64_t g1lo{}, g1hi{};
                                if(compute_eff_granule_range(oc.eff, oc.size_m1, ci, g1lo, g1hi))
                                {
                                    if(auto const* pe{lookup_perm_extent(oc.tags, g1lo, g1hi)})
                                    { st.add_perm_tag({oc.tags, pe->first_g, pe->last_g, t1}); }
                                }
                            }
                        }
                        return;
                    }
                }
                if(!may_clobber_shadow(inst)) { return; }
                auto* const ci{::llvm::dyn_cast<::llvm::CallInst>(&inst)};
                if(ci && !shared_lease_mode && ci->getMetadata("uwvm.memtag.private.disjoint_activate") != nullptr)
                {
                    // claim/claimz/activate trap on any nonzero shadow granule, so they
                    // can never modify any granule already proven to carry a nonzero tag.
                    auto keep_nonzero = [&](auto& vec)
                    {
                        vec.erase(::std::remove_if(vec.begin(), vec.end(),
                            [&](auto const& item) { return !is_nonzero_tag(item.tag); }),
                            vec.end());
                    };
                    keep_nonzero(st.granules);
                    keep_nonzero(st.spans);
                    keep_nonzero(st.points);
                    keep_nonzero(st.ranges);
                }
                else
                {
                    st.clear();
                }
                if(shared_lease_mode && st.lease_zero) { return; }
                // Check if this clobber is a private ADM16 claim/activate/store with constant span.
                if(ci)
                {
                    auto const* md{ci->getMetadata("uwvm.memtag.private.span")};
                    auto* callee{ci->getCalledFunction()};
                    if(md && md->getNumOperands() >= 2u && callee && ci->getType()->isIntegerTy(64u))
                    {
                        auto const* mem_ci{::llvm::mdconst::dyn_extract<::llvm::ConstantInt>(md->getOperand(0))};
                        auto const* len_ci{::llvm::mdconst::dyn_extract<::llvm::ConstantInt>(md->getOperand(1))};
                        if(mem_ci && len_ci && len_ci->getZExtValue() > 0u)
                        {
                            ::llvm::Value* input_arg{};
                            bool input_aligned{};
                            unsigned span_tstart{60u};
                            for(unsigned i{}, n{ci->arg_size()}; i != n; ++i)
                            {
                                if(callee->getAttributes().hasParamAttr(i, "uwvm.memtag.preserves.low60"))
                                {
                                    input_arg = ci->getArgOperand(i);
                                    input_aligned = callee->getAttributes().hasParamAttr(i, "uwvm.memtag.aligned.on.return");
                                    span_tstart = 60u;
                                    break;
                                }
                                if(callee->getAttributes().hasParamAttr(i, "uwvm.memtag.preserves.tag56"))
                                {
                                    input_arg = ci->getArgOperand(i);
                                    input_aligned = callee->getAttributes().hasParamAttr(i, "uwvm.memtag.aligned.on.return");
                                    span_tstart = 56u;
                                    break;
                                }
                            }
                            if(input_arg)
                            {
                                auto const mem_i{static_cast<::std::int64_t>(mem_ci->getZExtValue())};
                                auto* const span_cxt{ci->getNextNode() ? ci->getNextNode() : static_cast<::llvm::Instruction*>(ci)};
                                auto* const r1{canonical_addr_root(ci, span_cxt)};
                                ::std::uint64_t const span_untag_mask{~(UINT64_C(15) << span_tstart)};
                                ::llvm::Value* peeled_in{input_arg};
                                if(input_aligned)
                                {
                                    if(auto* const bo_or{::llvm::dyn_cast<::llvm::BinaryOperator>(peeled_in)};
                                       bo_or && bo_or->getOpcode() == ::llvm::Instruction::Or)
                                    {
                                        auto peel_aligned_or = [&](::llvm::Value* hi_part, ::llvm::Value* lo_part) -> ::llvm::Value*
                                        {
                                            ::llvm::Value* hi_tmp{};
                                            ::llvm::ConstantInt* hi_m{};
                                            if(!match(hi_part, m_c_And(m_Value(hi_tmp), m_ConstantInt(hi_m))) ||
                                               (hi_m->getZExtValue() & span_untag_mask) != 0u)
                                            { return nullptr; }
                                            ::llvm::Value* src{};
                                            ::llvm::ConstantInt* lo_m{};
                                            if(match(lo_part, m_c_And(m_Value(src), m_ConstantInt(lo_m))) &&
                                               ((lo_m->getZExtValue() | UINT64_C(0xf)) == span_untag_mask ||
                                                (lo_m->getZExtValue() | UINT64_C(0xf)) == UINT64_C(0x00ffffffffffffff) ||
                                                (lo_m->getZExtValue() | UINT64_C(0xf)) == UINT64_C(0x0000ffffffffffff)))
                                            { return src; }
                                            return nullptr;
                                        };
                                        if(auto* const p{peel_aligned_or(bo_or->getOperand(0), bo_or->getOperand(1))})
                                        { peeled_in = p; }
                                        else if(auto* const p2{peel_aligned_or(bo_or->getOperand(1), bo_or->getOperand(0))})
                                        { peeled_in = p2; }
                                    }
                                    else
                                    {
                                        ::llvm::Value* src{};
                                        ::llvm::ConstantInt* lo_m{};
                                        if(match(peeled_in, m_c_And(m_Value(src), m_ConstantInt(lo_m))) &&
                                           ((lo_m->getZExtValue() | UINT64_C(0xf)) == span_untag_mask ||
                                            (lo_m->getZExtValue() | UINT64_C(0xf)) == UINT64_C(0x00ffffffffffffff) ||
                                            (lo_m->getZExtValue() | UINT64_C(0xf)) == UINT64_C(0x0000ffffffffffff)))
                                        { peeled_in = src; }
                                    }
                                }
                                auto* const r2{canonical_addr_root(peeled_in, span_cxt)};
                                auto const span_b{len_ci->getZExtValue()};
                                st.add_span({mem_i, r1, r2, span_b, tag_key{ci, span_tstart}});
                                if(ci->getMetadata("uwvm.memtag.preserves.tag") != nullptr)
                                {
                                    auto const in_tk{canonical_tag_from_raw(input_arg, span_tstart, ci)};
                                    if(in_tk.root && in_tk != tag_key{ci, span_tstart})
                                    {
                                        st.add_span({mem_i, r1, r2, span_b, in_tk});
                                    }
                                }
                            }
                        }
                    }
                }
            };

            // Collect reachable blocks in RPO order and pre-parse block-end checks.
            ::llvm::ReversePostOrderTraversal<::llvm::Function*> rpot(&function);
            ::llvm::SmallVector<::llvm::BasicBlock*, 64> rpo(rpot.begin(), rpot.end());
            ::llvm::DenseMap<::llvm::BasicBlock*, parsed_check> checks;
            for(auto* bb : rpo)
            {
                auto pc{parse_block_check(*bb)};
                if(pc.load_count != 0u) { checks[bb] = pc; }
            }

            ::llvm::DenseMap<::llvm::BasicBlock*, fact_state> in_states;
            ::llvm::DenseMap<::llvm::BasicBlock*, fact_state> out_normal;
            ::llvm::DenseMap<::llvm::BasicBlock*, fact_state> out_good;

            auto edge_out_state = [&](::llvm::BasicBlock* pred, ::llvm::BasicBlock* succ) -> fact_state
            {
                auto it_chk{checks.find(pred)};
                if(it_chk != checks.end() && it_chk->second.good_bb == succ)
                {
                    return out_good[pred];
                }
                fact_state st{out_normal[pred]};
                if(!shared_lease_mode) { return st; }
                auto* br{::llvm::dyn_cast<::llvm::BranchInst>(pred->getTerminator())};
                if(!br || !br->isConditional() || br->getSuccessor(0) == br->getSuccessor(1)) { return st; }
                bool const is_true{br->getSuccessor(0) == succ};
                auto* cmp{::llvm::dyn_cast<::llvm::ICmpInst>(br->getCondition())};
                if(!cmp) { return st; }
                ::llvm::Value* v{};
                bool edge_zero{};
                bool edge_nonzero{};
                auto* op0{cmp->getOperand(0)};
                auto* op1{cmp->getOperand(1)};
                auto const pred_code{cmp->getPredicate()};
                if(threaded_scalar_mode && cmp->isEquality())
                {
                    bool const h0{is_threaded_held_load(op0)};
                    bool const h1{is_threaded_held_load(op1)};
                    if(h0 != h1)
                    {
                        auto* const other_op{h0 ? op1 : op0};
                        bool const edge_eq{(is_true && pred_code == ::llvm::ICmpInst::ICMP_EQ) ||
                                           (!is_true && pred_code == ::llvm::ICmpInst::ICMP_NE)};
                        if(::llvm::isa<::llvm::ConstantPointerNull>(other_op))
                        {
                            if(edge_eq && threaded_leave_fn)
                            {
                                auto* const other_succ{br->getSuccessor(is_true ? 1u : 0u)};
                                for(auto const& inst : *other_succ)
                                {
                                    if(auto const* ci{::llvm::dyn_cast<::llvm::CallInst>(&inst)};
                                       ci && ci->getCalledFunction() == threaded_leave_fn)
                                    { st.clear(); st.lease_zero = true; break; }
                                }
                            }
                            return st;
                        }
                        // Comparison against gate pointer: held != gate means no lease held.
                        if(!edge_eq) { st.clear(); st.lease_zero = true; }
                        return st;
                    }
                }
                auto* ci1{::llvm::dyn_cast<::llvm::ConstantInt>(op1)};
                auto* ci0{::llvm::dyn_cast<::llvm::ConstantInt>(op0)};
                if(ci1 && ci1->isZero())
                {
                    v = op0;
                    if(pred_code == ::llvm::ICmpInst::ICMP_EQ || pred_code == ::llvm::ICmpInst::ICMP_ULE)
                    { edge_zero = is_true; edge_nonzero = !is_true; }
                    else if(pred_code == ::llvm::ICmpInst::ICMP_NE || pred_code == ::llvm::ICmpInst::ICMP_UGT)
                    { edge_zero = !is_true; edge_nonzero = is_true; }
                }
                else if(ci0 && ci0->isZero())
                {
                    v = op1;
                    if(pred_code == ::llvm::ICmpInst::ICMP_EQ || pred_code == ::llvm::ICmpInst::ICMP_UGE)
                    { edge_zero = is_true; edge_nonzero = !is_true; }
                    else if(pred_code == ::llvm::ICmpInst::ICMP_NE || pred_code == ::llvm::ICmpInst::ICMP_ULT)
                    { edge_zero = !is_true; edge_nonzero = is_true; }
                }
                if(!v) { return st; }
                if(auto* call{::llvm::dyn_cast<::llvm::CallInst>(v)};
                   call && (call->getCalledFunction() == shared_acq_fn || call->getCalledFunction() == threaded_enter_fn))
                {
                    if(edge_zero) { st.clear(); st.lease_zero = true; }
                    else if(edge_nonzero) { st.clear(); st.lease_zero = false; }
                }
                else if(edge_zero && is_lease_value(v))
                {
                    auto* const other_succ{br->getSuccessor(is_true ? 1u : 0u)};
                    bool other_releases{};
                    if(shared_rel_fn)
                    {
                        for(auto const& inst : *other_succ)
                        {
                            if(auto const* ci{::llvm::dyn_cast<::llvm::CallInst>(&inst)};
                               ci && ci->getCalledFunction() == shared_rel_fn)
                            { other_releases = true; break; }
                        }
                    }
                    if(other_releases)
                    {
                        st.clear();
                        st.lease_zero = true;
                    }
                }
                return st;
            };

            // Entry block starts with empty known facts (and no lease held in shared mode).
            in_states[&function.getEntryBlock()].initialized = true;
            in_states[&function.getEntryBlock()].lease_zero = shared_lease_mode;

            constexpr unsigned max_iters{8u};
            bool converged{};
            for(unsigned iter{}; iter != max_iters; ++iter)
            {
                bool any_change{};
                for(auto* bb : rpo)
                {
                    fact_state in{};
                    if(bb == &function.getEntryBlock())
                    {
                        in.initialized = true;
                        in.lease_zero = shared_lease_mode;
                    }
                    else
                    {
                        for(auto* pred : ::llvm::predecessors(bb))
                        {
                            if(out_normal.find(pred) == out_normal.end()) { continue; } // unvisited backedge = TOP
                            in.intersect_with(edge_out_state(pred, bb));
                        }
                        if(!in.initialized) { in.initialized = true; }
                        in.prune_non_dominating(bb, dt);
                    }
                    auto& prev_in{in_states[bb]};
                    if(iter != 0u && prev_in == in) { continue; }
                    prev_in = in;
                    any_change = true;

                    fact_state cur{in};
                    for(auto& inst : *bb) { apply_instruction(inst, cur); }
                    out_normal[bb] = cur;

                    auto it_chk{checks.find(bb)};
                    if(it_chk != checks.end())
                    {
                        auto const& pc{it_chk->second};
                        fact_state good{cur};
                        if(!good.lease_zero)
                        {
                            for(unsigned k{}; k != pc.load_count; ++k)
                            {
                                auto const& e{pc.loads[k]};
                                auto const d{decompose_granule(e.granule_idx, e.load, e.tags)};
                                auto const tk{canonical_tag_for_access(e.tag, d, e.tags, e.load)};
                                good.add_granule({e.tags, d.is_shifted, d.canon_base, d.granule_off, tk});
                                if(d.has_exact_byte)
                                {
                                    good.add_byte_point({e.tags, d.byte_base, d.byte_off, tk});
                                }
                                ::std::uint64_t glo{}, ghi{};
                                if(compute_granule_range(e.granule_idx, e.load, glo, ghi))
                                {
                                    if(auto const* pe{lookup_perm_extent(e.tags, glo, ghi)})
                                    { good.add_perm_tag({e.tags, pe->first_g, pe->last_g, tk}); }
                                }
                            }
                        }
                        out_good[bb] = ::std::move(good);
                    }
                }
                if(!any_change) { converged = true; break; }
            }
            // If a complex irreducible loop did not converge within max_iters,
            // fall back conservatively (clear in-states) — still catches intra-block
            // claims and stays 100% sound.
            if(!converged)
            {
                for(auto* bb : rpo)
                {
                    in_states[bb].clear();
                    in_states[bb].perm_tags.clear();
                    in_states[bb].lease_zero = false;
                    in_states[bb].initialized = true;
                }
            }

            bool changed{};
            ::llvm::SmallVector<::llvm::CallInst*, 16> outlined_to_erase{};
            for(auto* bb : rpo)
            {
                auto it_chk{checks.find(bb)};
                bool const has_inline_chk{it_chk != checks.end()};
                fact_state cur{in_states[bb]};
                bool proven[2]{};
                decomposed_granule decs[2]{};
                for(auto& inst : *bb)
                {
                    if(auto* ci{::llvm::dyn_cast<::llvm::CallInst>(&inst)})
                    {
                        parsed_outlined_check oc{};
                        if(parse_outlined_check(ci, oc))
                        {
                            auto const mem_idx{shadow_memory_index(oc.tags)};
                            auto const base_tag{canonical_tag_from_raw(oc.raw, oc.tstart, ci)};
                            auto const d0{decompose_effective_byte(oc.eff, 0u, ci, oc.tags)};
                            auto const t0{canonical_tag_for_access(base_tag, d0, oc.tags, ci)};
                            bool p0{cur.proves(oc.tags, mem_idx, d0, t0)};
                            if(!p0 && !cur.spans.empty())
                            { p0 = proves_span_var(cur, oc.tags, mem_idx, oc.eff, 0u, ci, t0); }
                            if(!p0 && !cur.perm_tags.empty())
                            {
                                ::std::uint64_t g0lo{}, g0hi{};
                                if(compute_eff_granule_range(oc.eff, 0u, ci, g0lo, g0hi))
                                { p0 = cur.proves_perm(oc.tags, g0lo, g0hi, t0); }
                            }
                            if(!oc.is_two)
                            {
                                if(p0)
                                {
                                    outlined_to_erase.push_back(ci);
                                    changed = true;
                                    continue;
                                }
                            }
                            else
                            {
                                auto const d1{decompose_effective_byte(oc.eff, oc.size_m1, ci, oc.tags)};
                                auto const t1{canonical_tag_for_access(base_tag, d1, oc.tags, ci)};
                                bool p1{cur.proves(oc.tags, mem_idx, d1, t1)};
                                if(!p1 && !cur.spans.empty())
                                { p1 = proves_span_var(cur, oc.tags, mem_idx, oc.eff, oc.size_m1, ci, t1); }
                                if(!p1 && !cur.perm_tags.empty())
                                {
                                    ::std::uint64_t g1lo{}, g1hi{};
                                    if(compute_eff_granule_range(oc.eff, oc.size_m1, ci, g1lo, g1hi))
                                    { p1 = cur.proves_perm(oc.tags, g1lo, g1hi, t1); }
                                }
                                if(p0 && p1)
                                {
                                    outlined_to_erase.push_back(ci);
                                    changed = true;
                                    continue;
                                }
                                if(!p0 && !p1 && t0 == t1)
                                {
                                    if(cur.proves_forward_squeeze(oc.tags, d0, d1, t0)) { p0 = true; }
                                    else if(cur.proves_backward_squeeze(oc.tags, d0, d1, t0)) { p1 = true; }
                                }
                                bool same_granule{d0.canon_base && d0.canon_base == d1.canon_base && d0.granule_off == d1.granule_off};
                                if(!same_granule)
                                {
                                    auto const kb{safe_known_bits(oc.eff, ci)};
                                    same_granule = ((kb.getMaxValue().getZExtValue() & 15u) + oc.size_m1) < 16u;
                                }
                                if((p0 || p1 || same_granule) && oc.chk1_peer != nullptr)
                                {
                                    ::llvm::IRBuilder<> rb{ci};
                                    auto* const chk_eff{(p0 && !p1) ? rb.CreateAdd(oc.eff, rb.getInt64(oc.size_m1)) : oc.eff};
                                    auto* const rep{rb.CreateCall(oc.chk1_peer, {oc.raw, chk_eff, ci->getArgOperand(3u)})};
                                    rep->setCallingConv(ci->getCallingConv());
                                    outlined_to_erase.push_back(ci);
                                    changed = true;
                                }
                            }
                        }
                    }
                    if(has_inline_chk)
                    {
                        auto const& pc{it_chk->second};
                        for(unsigned k{}; k != pc.load_count; ++k)
                        {
                            if(&inst == pc.loads[k].load)
                            {
                                auto const& e{pc.loads[k]};
                                decs[k] = decompose_granule(e.granule_idx, e.load, e.tags);
                                auto const tk{canonical_tag_for_access(e.tag, decs[k], e.tags, e.load)};
                                auto const mem_idx{shadow_memory_index(e.tags)};
                                bool ok{cur.proves(e.tags, mem_idx, decs[k], tk)};
                                if(!ok && !cur.spans.empty())
                                {
                                    ::llvm::Value* g_eff{}; ::llvm::ConstantInt* g_sh{};
                                    ::llvm::Value* g_cur{e.granule_idx};
                                    if(auto* gze{::llvm::dyn_cast<::llvm::ZExtInst>(g_cur)}) { g_cur = gze->getOperand(0); }
                                    if(match(g_cur, m_LShr(m_Value(g_eff), m_ConstantInt(g_sh))) && g_sh->equalsInt(4u))
                                    { ok = proves_span_var(cur, e.tags, mem_idx, g_eff, 0u, e.load, tk); }
                                }
                                if(!ok && !cur.perm_tags.empty())
                                {
                                    ::std::uint64_t glo{}, ghi{};
                                    if(compute_granule_range(e.granule_idx, e.load, glo, ghi))
                                    { ok = cur.proves_perm(e.tags, glo, ghi, tk); }
                                }
                                proven[k] = ok;
                            }
                        }
                    }
                    apply_instruction(inst, cur);
                }
                if(!has_inline_chk) { continue; }
                auto const& pc{it_chk->second};
                bool fully_elided{};
                if(pc.load_count == 1u)
                {
                    if(proven[0])
                    {
                        pc.cmp->replaceAllUsesWith(::llvm::ConstantInt::getBool(
                            function.getContext(), pc.eq_is_good));
                        changed = true;
                        fully_elided = true;
                    }
                }
                else if(pc.load_count == 2u)
                {
                    if(!proven[0] && !proven[1] &&
                       pc.loads[0].tags == pc.loads[1].tags &&
                       pc.loads[0].expected_val == pc.loads[1].expected_val &&
                       decs[0].has_exact_byte && decs[1].has_exact_byte &&
                       decs[0].byte_base == decs[1].byte_base &&
                       decs[0].byte_off != decs[1].byte_off)
                    {
                        unsigned const lo_k{decs[0].byte_off < decs[1].byte_off ? 0u : 1u};
                        unsigned const hi_k{1u - lo_k};
                        auto const tk0{canonical_tag_for_access(pc.loads[lo_k].tag, decs[lo_k], pc.loads[lo_k].tags, pc.loads[lo_k].load)};
                        auto const tk1{canonical_tag_for_access(pc.loads[hi_k].tag, decs[hi_k], pc.loads[hi_k].tags, pc.loads[hi_k].load)};
                        if(tk0 == tk1)
                        {
                            if(cur.proves_forward_squeeze(pc.loads[0].tags, decs[lo_k], decs[hi_k], tk0))
                            { proven[lo_k] = true; }
                            else if(cur.proves_backward_squeeze(pc.loads[0].tags, decs[lo_k], decs[hi_k], tk0))
                            { proven[hi_k] = true; }
                        }
                    }
                    if(proven[0] && proven[1])
                    {
                        pc.cmp->replaceAllUsesWith(::llvm::ConstantInt::getBool(
                            function.getContext(), pc.eq_is_good));
                        changed = true;
                        fully_elided = true;
                    }
                    else if(!proven[0] && !proven[1] &&
                            pc.loads[0].tags == pc.loads[1].tags &&
                            pc.loads[0].expected_val == pc.loads[1].expected_val &&
                            decs[0].canon_base && decs[0].is_shifted == decs[1].is_shifted &&
                            decs[0].canon_base == decs[1].canon_base &&
                            decs[0].granule_off == decs[1].granule_off)
                    {
                        if(dt.dominates(pc.loads[0].load, pc.loads[1].load))
                        {
                            pc.loads[1].load->replaceAllUsesWith(pc.loads[0].load);
                            changed = true;
                        }
                        else if(dt.dominates(pc.loads[1].load, pc.loads[0].load))
                        {
                            pc.loads[0].load->replaceAllUsesWith(pc.loads[1].load);
                            changed = true;
                        }
                    }
                    else
                    {
                        // Replace any single proven load with its expected tag
                        // value so InstCombine collapses xor(tag, tag) -> 0
                        // and deletes the redundant shadow load + ALU.
                        for(unsigned k{}; k != 2u; ++k)
                        {
                            if(proven[k] && dt.dominates(pc.loads[k].expected_val, pc.loads[k].load))
                            {
                                pc.loads[k].load->replaceAllUsesWith(pc.loads[k].expected_val);
                                changed = true;
                            }
                        }
                    }
                }

                // Shared-lease hot-edge bypass: when a shared shadow check block
                // (or 2-block unaligned check chain bb -> bb2 -> effect) merges
                // the hot lease-already-held edge (end <= L, end > 0 => L != 0)
                // with a cold acquire_ok edge, redirect the hot edge directly to
                // the proven continuation whenever out_normal[pred] proves the
                // shadow check(s). Handles PHINodes placed in bb by SROA/Mem2Reg
                // (e.g. merged reader.length) by materializing a bypass PHI in
                // the single-predecessor target block.
                if(!fully_elided && shared_lease_mode && converged)
                {
                    auto is_pure_non_phi_check = [&](::llvm::BasicBlock* chk_bb, parsed_check const& p,
                                                     ::llvm::SmallPtrSet<::llvm::BasicBlock*, 4> const& allowed_users) -> bool
                    {
                        for(auto& inst : *chk_bb)
                        {
                            if(::llvm::isa<::llvm::PHINode>(&inst)) { continue; }
                            bool const is_chk_load{
                                &inst == p.loads[0].load ||
                                (p.load_count == 2u && &inst == p.loads[1].load)};
                            if(!is_chk_load && &inst != p.br &&
                               (inst.mayHaveSideEffects() || inst.mayReadFromMemory()))
                            { return false; }
                            for(auto* u : inst.users())
                            {
                                auto* ui{::llvm::dyn_cast<::llvm::Instruction>(u)};
                                if(!ui || !allowed_users.contains(ui->getParent()))
                                { return false; }
                            }
                        }
                        return true;
                    };

                    auto* const bad1{pc.br->getSuccessor(pc.eq_is_good ? 1u : 0u)};
                    // Check if pc.good_bb is an optional 2nd single-predecessor check block (bb2).
                    ::llvm::BasicBlock* bb2{};
                    parsed_check const* pc2{};
                    ::llvm::BasicBlock* bad2{};
                    if(auto it2{checks.find(pc.good_bb)};
                       it2 != checks.end() && pc.good_bb->getSinglePredecessor() == bb &&
                       !::llvm::isa<::llvm::PHINode>(pc.good_bb->front()))
                    {
                        bb2 = pc.good_bb;
                        pc2 = &it2->second;
                        bad2 = pc2->br->getSuccessor(pc2->eq_is_good ? 1u : 0u);
                    }

                    ::llvm::SmallVector<::llvm::BasicBlock*, 4> preds(::llvm::predecessors(bb));
                    if(preds.size() < 2u) { continue; }
                    for(auto* pred : preds)
                    {
                        if(pred == bb || dt.dominates(bb, pred)) { continue; }
                        auto it_pout{out_normal.find(pred)};
                        if(it_pout == out_normal.end() || it_pout->second.lease_zero) { continue; }
                        auto* pbr{::llvm::dyn_cast<::llvm::BranchInst>(pred->getTerminator())};
                        if(!pbr || !pbr->isConditional() || pbr->getSuccessor(0) == pbr->getSuccessor(1)) { continue; }
                        unsigned const succ_idx{pbr->getSuccessor(0) == bb ? 0u : 1u};
                        if(pbr->getSuccessor(succ_idx) != bb) { continue; }
                        auto* pcmp{::llvm::dyn_cast<::llvm::ICmpInst>(pbr->getCondition())};
                        if(!pcmp) { continue; }
                        auto const pp{pcmp->getPredicate()};
                        bool const edge_true{succ_idx == 0u};
                        if(threaded_scalar_mode)
                        {
                            if(!pcmp->isEquality()) { continue; }
                            bool const edge_eq{(edge_true && pp == ::llvm::ICmpInst::ICMP_EQ) ||
                                               (!edge_true && pp == ::llvm::ICmpInst::ICMP_NE)};
                            if(!edge_eq) { continue; }
                            auto* const o0{pcmp->getOperand(0)};
                            auto* const o1{pcmp->getOperand(1)};
                            bool const ok_held{
                                (is_threaded_held_load(o0) && !::llvm::isa<::llvm::ConstantPointerNull>(o1)) ||
                                (is_threaded_held_load(o1) && !::llvm::isa<::llvm::ConstantPointerNull>(o0))};
                            if(!ok_held) { continue; }
                        }
                        else
                        {
                            // Identify (end <= L) or (end < L) holding on edge pred -> bb.
                            ::llvm::Value* end_v{};
                            ::llvm::Value* lease_v{};
                            if((edge_true && (pp == ::llvm::ICmpInst::ICMP_ULE || pp == ::llvm::ICmpInst::ICMP_ULT)) ||
                               (!edge_true && (pp == ::llvm::ICmpInst::ICMP_UGT || pp == ::llvm::ICmpInst::ICMP_UGE)))
                            {
                                end_v = pcmp->getOperand(0);
                                lease_v = pcmp->getOperand(1);
                            }
                            else if((edge_true && (pp == ::llvm::ICmpInst::ICMP_UGE || pp == ::llvm::ICmpInst::ICMP_UGT)) ||
                                    (!edge_true && (pp == ::llvm::ICmpInst::ICMP_ULT || pp == ::llvm::ICmpInst::ICMP_ULE)))
                            {
                                lease_v = pcmp->getOperand(0);
                                end_v = pcmp->getOperand(1);
                            }
                            if(!end_v || !lease_v || !is_lease_value(lease_v)) { continue; }
                            if(!::llvm::isKnownNonZero(end_v, ::llvm::SimplifyQuery(dl, &dt, &ac, pbr))) { continue; }
                        }

                        auto proves_check = [&](parsed_check const& chk) -> bool
                        {
                            for(unsigned k{}; k != chk.load_count; ++k)
                            {
                                auto const& e{chk.loads[k]};
                                auto const d{decompose_granule(e.granule_idx, pbr, e.tags)};
                                auto const tk{canonical_tag_for_access(e.tag, d, e.tags, pbr)};
                                auto const mem_idx{shadow_memory_index(e.tags)};
                                if(!it_pout->second.proves(e.tags, mem_idx, d, tk)) { return false; }
                            }
                            return true;
                        };
                        if(!proves_check(pc)) { continue; }

                        // Try 2-hop bypass (skip both bb and bb2) first, else 1-hop (skip bb).
                        bool two_hop{};
                        ::llvm::BasicBlock* target{pc.good_bb};
                        ::llvm::BasicBlock* chain_tail{bb};
                        ::llvm::SmallPtrSet<::llvm::BasicBlock*, 4> skipped_set;
                        skipped_set.insert(bb);
                        skipped_set.insert(bad1);
                        if(bb2 && proves_check(*pc2))
                        {
                            ::llvm::SmallPtrSet<::llvm::BasicBlock*, 4> set2{skipped_set};
                            set2.insert(bb2);
                            set2.insert(bad2);
                            if(is_pure_non_phi_check(bb, pc, set2) && is_pure_non_phi_check(bb2, *pc2, set2))
                            {
                                two_hop = true;
                                target = pc2->good_bb;
                                chain_tail = bb2;
                                skipped_set = set2;
                            }
                        }
                        if(!two_hop && !is_pure_non_phi_check(bb, pc, skipped_set)) { continue; }
                        if(pred == target || target->getSinglePredecessor() != chain_tail ||
                           ::llvm::isa<::llvm::PHINode>(target->front())) { continue; }

                        // Verify every PHINode in bb can safely split its outside uses at target.
                        bool phis_ok{true};
                        for(auto& phi : bb->phis())
                        {
                            auto* v_pred{phi.getIncomingValueForBlock(pred)};
                            if(auto* vi{::llvm::dyn_cast<::llvm::Instruction>(v_pred)};
                               vi && skipped_set.contains(vi->getParent()))
                            { phis_ok = false; break; }
                            for(auto& u : phi.uses())
                            {
                                auto* ui{::llvm::dyn_cast<::llvm::Instruction>(u.getUser())};
                                if(!ui) { phis_ok = false; break; }
                                if(skipped_set.contains(ui->getParent())) { continue; }
                                if(auto* uphi{::llvm::dyn_cast<::llvm::PHINode>(ui)})
                                {
                                    if(!dt.dominates(target, uphi->getIncomingBlock(u)))
                                    { phis_ok = false; break; }
                                }
                                else if(!dt.dominates(target, ui->getParent()))
                                { phis_ok = false; break; }
                            }
                            if(!phis_ok) { break; }
                        }
                        if(!phis_ok) { continue; }

                        // Materialize bypass PHIs in target (which currently has single pred chain_tail).
                        for(auto& phi : bb->phis())
                        {
                            auto* v_pred{phi.getIncomingValueForBlock(pred)};
                            bool has_outside_use{};
                            for(auto* u : phi.users())
                            {
                                auto* ui{::llvm::cast<::llvm::Instruction>(u)};
                                if(!skipped_set.contains(ui->getParent())) { has_outside_use = true; break; }
                            }
                            if(has_outside_use)
                            {
                                auto* new_phi{::llvm::PHINode::Create(phi.getType(), 2u, phi.getName() + ".bypass")};
                                new_phi->insertBefore(target->begin());
                                new_phi->addIncoming(v_pred, pred);
                                new_phi->addIncoming(&phi, chain_tail);
                                phi.replaceUsesWithIf(new_phi, [&](::llvm::Use& u)
                                {
                                    auto* ui{::llvm::cast<::llvm::Instruction>(u.getUser())};
                                    return ui != new_phi && !skipped_set.contains(ui->getParent());
                                });
                            }
                            phi.removeIncomingValue(pred, /*DeletePHIIfEmpty=*/false);
                        }
                        pbr->setSuccessor(succ_idx, target);
                        dt.recalculate(function);
                        changed = true;
                        break; // target now has 2 preds; single hot pred handled.
                    }
                }
            }
            for(auto* dead_ci : outlined_to_erase) { dead_ci->eraseFromParent(); }
            return changed ? ::llvm::PreservedAnalyses::none() : ::llvm::PreservedAnalyses::all();
        }
    };
}
