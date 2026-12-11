// Private ThreadedLlvmChild members, after fixed_call_target.
        using native_poll_witnesses=::llvm::DenseMap<::llvm::LoadInst const*,::llvm::CallInst const*>;

        // Every reachable cycle has an edge that does not advance in reverse
        // postorder. Check its destination and keep the old checks in blocks
        // outside that traversal. Placement is computed before splitting any
        // blocks. The final native cycle proof still checks the optimized CFG.
        [[nodiscard]] static ::llvm::DenseMap<::llvm::BasicBlock const*,bool> cancellation_cycle_blocks(::llvm::Function& function)
        {
            ::llvm::DenseMap<::llvm::BasicBlock const*,bool> checks;
            ::llvm::ReversePostOrderTraversal<::llvm::Function*> visited{&function};
            ::llvm::DenseMap<::llvm::BasicBlock const*,::std::size_t> rank;
            for(auto* block:visited)rank.try_emplace(block,rank.size());
            for(auto const& block:function)
            {
                auto const position=rank.find(&block);
                if(position==rank.end() || ::std::any_of(::llvm::pred_begin(&block),::llvm::pred_end(&block),[&](auto const* from){
                    auto const predecessor=rank.find(from);
                    return predecessor==rank.end() || predecessor->second>=position->second;
                })) checks.try_emplace(&block,true);
            }
            return checks;
        }

        // A fast success may bypass only the original zero-result edge. No
        // guest effect, instruction using the result, or intermediate computation
        // may sit between the checked call and its branch.
        [[nodiscard]] static ::llvm::BasicBlock* poll_continuation(::llvm::CallInst& call) noexcept
        {
            if(!call.hasOneUse())return nullptr;
            auto* next=call.getNextNode();
            if(auto* sw=::llvm::dyn_cast_or_null<::llvm::SwitchInst>(next))
            {
                if(sw->getCondition()!=&call||sw->getNumCases()!=1u)return nullptr;
                auto item=sw->case_begin();
                return item->getCaseValue()->isZero()&&item->getCaseSuccessor()!=sw->getDefaultDest() ?
                    item->getCaseSuccessor() : nullptr;
            }
            auto* cmp=::llvm::dyn_cast_or_null<::llvm::ICmpInst>(next);
            if(!cmp||!cmp->isEquality()||!cmp->hasOneUse())return nullptr;
            auto* zero=::llvm::dyn_cast<::llvm::ConstantInt>(cmp->getOperand(1u));
            auto* branch=::llvm::dyn_cast_or_null<::llvm::CondBrInst>(cmp->getNextNode());
            if(cmp->getOperand(0u)!=&call||!zero||!zero->isZero()||!branch||
               branch->getCondition()!=cmp||branch->getSuccessor(0u)==branch->getSuccessor(1u))return nullptr;
            return branch->getSuccessor(cmp->getPredicate()==::llvm::CmpInst::ICMP_EQ?0u:1u);
        }

        struct poll_scope
        {
            ::llvm::ConstantInt const* function{};
            ::llvm::Value const* token{};
            bool operator==(poll_scope const&) const noexcept=default;
        };
        [[nodiscard]] static poll_scope fixed_poll_scope(::llvm::CallInst const& call) noexcept
        {
            auto* function=::llvm::dyn_cast<::llvm::ConstantInt>(call.getArgOperand(0u));
            auto* token=call.arg_size()==2u?call.getArgOperand(1u):nullptr;
            // SSA definitions in a loop can supply different values on its
            // next iteration. Only compare tokens fixed for the activation.
            if(token&&!::llvm::isa<::llvm::ConstantInt,::llvm::Argument>(token))
            {
                auto* instruction=::llvm::dyn_cast<::llvm::Instruction>(token);
                if(!instruction||instruction->getParent()!=&call.getFunction()->getEntryBlock())return {};
            }
            return {function,token};
        }
        struct poll_block
        {
            poll_scope incoming{},checked{};
            ::llvm::BasicBlock* continued{};
            bool has_call{},has_non_bridge_call{},incoming_dirty{},reached{};
        };
        // A zero-result poll has published its function and (for ROS) checked
        // the owner against the active child. Rejection, PC and authentication
        // are worker-private. Same-function host bridges preserve function and
        // authentication (they can only raise rejected/stop on fault), whereas
        // any Wasm or import call invalidates the scope. The stop byte is live.
        static void propagate_poll_scopes(::llvm::BasicBlock& entry,::llvm::DenseMap<::llvm::BasicBlock*,poll_block>& blocks)
        {
            ::llvm::SmallVector<::llvm::BasicBlock*,32> pending{&entry};
            blocks.find(&entry)->second.reached=true;
            while(!pending.empty())
            {
                auto* block=pending.pop_back_val();
                auto const& from=blocks.find(block)->second;
                for(auto* next: ::llvm::successors(block))
                {
                    poll_scope scope{};
                    bool dirty{};
                    if(from.continued==next)
                    {
                        scope=from.checked;
                        dirty=false;
                    }
                    else if(from.has_non_bridge_call)
                    {
                        scope={};
                        dirty=true;
                    }
                    else
                    {
                        scope=from.incoming;
                        dirty=from.incoming_dirty||from.has_call;
                    }
                    auto& to=blocks.find(next)->second;
                    if(!to.reached)
                    {
                        to.reached=true;
                        to.incoming=scope;
                        to.incoming_dirty=dirty;
                    }
                    else
                    {
                        bool changed{};
                        if(to.incoming.function&&to.incoming!=scope){to.incoming={};changed=true;}
                        if(!to.incoming_dirty&&dirty){to.incoming_dirty=true;changed=true;}
                        if(!changed)continue;
                    }
                    // Each block enters the worklist at most 3 times (unreached ->
                    // scope/clean -> scope/dirty -> empty/dirty).
                    pending.push_back(next);
                }
            }
        }

        void inline_cancellation_loops(::llvm::Module& module,
            ::uwvm2::runtime::wasm_threads::threaded_llvm_module_limits room,native_poll_witnesses& witnesses,bool& attempted)
        {
            namespace emit=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details;
            auto const& admission=world_->admission();
            if(!::std::atomic_ref<unsigned char>::is_always_lock_free||CHAR_BIT!=8||
               admission.debug_observation()!=::uwvm2::runtime::wasm_threads::threaded_debug_observation::none||
               admission.instruction_control())return;
            auto& context=module.getContext();
            ::llvm::IRBuilder<> types(context);
            auto* ptr=types.getPtrTy();
            auto* byte=types.getInt8Ty();
            auto* word=types.getIntNTy(sizeof(::std::uintptr_t)*CHAR_BIT);
            auto* ordinary=module.getFunction(poll_name);
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
            auto* ros=module.getFunction(ros_poll_name);
#endif
            char const state_name[]{"uwvm.threaded.poll.state.v1"};
            if(module.getNamedValue(state_name)||externals_.size()>=256u)return;
            // Same-function host bridges (memtag operations/accesses and scalar
            // region lease helpers) never change e->function, e->child, or ROS
            // authentication; on fault they set e->rejected and *stop_byte.
            ::llvm::SmallPtrSet<::llvm::Function const*,32> same_function_bridges;
            for(auto const& bridge:emitted_bridges_)
                if(bridge.declaration && memtag_bridge_replacement(*bridge.declaration,bridge.original)!=0u)
                    same_function_bridges.insert(bridge.declaration);
            for(char const* helper_name:{"uwvm.threaded.scalar.state.v1","uwvm.threaded.scalar.enter.v1","uwvm.threaded.scalar.leave.v1"})
                if(auto* helper=module.getFunction(helper_name))same_function_bridges.insert(helper);
            ::llvm::Function* state_fn{};
            auto* likely=::llvm::MDBuilder{context}.createBranchWeights(2000u,1u);
            struct site { ::llvm::CallInst* call; ::llvm::BasicBlock* continued; poll_scope expected; bool prior_any_call,prior_non_bridge_call; };
            struct func_poll_plan
            {
                ::llvm::Function* function{};
                ::llvm::SmallVector<site,8> loop_sites,bridge_sites;
                ::llvm::DenseMap<::llvm::BasicBlock*,poll_block> blocks{0u};
                ::llvm::Value *state{},*stop_byte{};
            };
            ::uwvm2::utils::container::std_vector<func_poll_plan> plans;
            for(auto& function:module)
            {
                if(function.isDeclaration())continue;
                ::llvm::DominatorTree dominators{function};
                ::llvm::LoopInfo loops{dominators};
                func_poll_plan plan;
                plan.function=&function;
                for(auto& block:function)
                {
                    auto& summary=plan.blocks[&block];
                    for(auto& inst:block)
                    {
                        auto const* effect=::llvm::dyn_cast<::llvm::CallBase>(&inst);
                        // This exact MOV touches only guest data and cannot change the active child or poll scope.
                        if(!effect || emit::is_threaded_scalar_move(*effect))continue;
                        auto* call=::llvm::dyn_cast<::llvm::CallInst>(&inst);
                        auto* target=call ? fixed_call_target(*call) : nullptr;
                        bool const is_poll=target&&(target==ordinary
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
                            || target==ros
#endif
                        );
                        if(is_poll)
                        {
                            bool const prior_any=summary.has_call;
                            bool const prior_non_bridge=summary.has_non_bridge_call;
                            summary.has_call=true;
                            if(auto* continued=poll_continuation(*call))
                            {
                                summary.continued=continued;
                                summary.checked=fixed_poll_scope(*call);
                                if(loops.getLoopFor(&block))
                                    plan.loop_sites.push_back({call,continued,summary.checked,prior_any,prior_non_bridge});
                                else if(prior_any && !prior_non_bridge && summary.checked.function)
                                    plan.bridge_sites.push_back({call,continued,summary.checked,prior_any,prior_non_bridge});
                            }
                            continue;
                        }
                        summary.has_call=true;
                        if(!target || !same_function_bridges.contains(target))
                            summary.has_non_bridge_call=true;
                    }
                }
                if(plan.loop_sites.empty() && plan.bridge_sites.empty())continue;
                propagate_poll_scopes(function.getEntryBlock(),plan.blocks);
                ::llvm::SmallVector<site,8> valid_bridges;
                for(auto const& s:plan.bridge_sites)
                {
                    auto const& binfo=plan.blocks.find(s.call->getParent())->second;
                    if(binfo.reached && binfo.incoming==s.expected)valid_bridges.push_back(s);
                }
                plan.bridge_sites=::std::move(valid_bridges);
                if(!plan.loop_sites.empty() || !plan.bridge_sites.empty())
                    plans.push_back(::std::move(plan));
            }
            auto emit_plan_sites = [&](func_poll_plan& plan, ::llvm::ArrayRef<site> sites) -> bool
            {
                if(sites.empty())return true;
                auto& function=*plan.function;
                if(!plan.state)
                {
                    if(room.instructions<35u||room.blocks<2u)return false;
                    attempted=true;
                    if(!state_fn)
                    {
                        state_fn=::llvm::Function::Create(::llvm::FunctionType::get(ptr,false),
                            ::llvm::Function::ExternalLinkage,state_name,module);
                        state_fn->addFnAttr(::llvm::Attribute::NoUnwind);
                        emit::apply_llvm_jit_host_calling_conv(*state_fn);
                        if(!add_external(*state_fn,address(&current_poll_state))){state_fn->eraseFromParent();return false;}
                    }
                    auto& entry=function.getEntryBlock();
                    ::llvm::IRBuilder<> start(&entry,entry.getFirstInsertionPt());
                    plan.state=emit::apply_llvm_jit_calling_conv(start.CreateCall(state_fn,{}),emit::get_llvm_jit_host_calling_conv());
                    plan.stop_byte=start.CreateLoad(ptr,start.CreateConstGEP1_64(byte,plan.state,offsetof(native_poll_state,stop_byte)));
                    room.instructions-=3u;
                }
                for(auto const& [call,continued,expected,prior_any_call,prior_non_bridge_call]:sites)
                {
                    auto* block=call->getParent();
                    auto const& binfo=plan.blocks.find(block)->second;
                    bool const scope_ok=expected.function&&binfo.reached&&binfo.incoming==expected&&!prior_non_bridge_call;
                    bool const pure_known=scope_ok&&!binfo.incoming_dirty&&!prior_any_call;
                    bool const bridge_known=scope_ok&&!pure_known;
                    auto const cost=pure_known?3u:(bridge_known?8u:32u);
                    auto const block_cost=pure_known?1u:2u;
                    if(room.instructions<cost||room.blocks<block_cost)return false;
                    auto* slow=block->splitBasicBlock(call->getIterator(),"threaded.poll.slow");
                    block->getTerminator()->eraseFromParent();
                    ::llvm::IRBuilder<> b(block);
                    if(!pure_known)
                    {
                        auto field=[&](::llvm::Type* type,::std::size_t offset)
                        {
                            auto* load=b.CreateLoad(type,b.CreateConstGEP1_64(byte,plan.state,offset));
                            load->setVolatile(true);
                            return load;
                        };
                        ::llvm::Value* ready=b.CreateIsNull(field(byte,offsetof(native_poll_state,rejected)));
                        if(!bridge_known)
                        {
                            ready=b.CreateAnd(ready,b.CreateICmpEQ(field(word,offsetof(native_poll_state,function)),call->getArgOperand(0u)));
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
                            if(call->arg_size()==2u)
                            {
                                auto* owner=b.CreateAnd(call->getArgOperand(1u),::llvm::ConstantInt::get(word,~::std::uintptr_t{1u}));
                                auto* valid_owner=b.CreateAnd(b.CreateIsNotNull(owner),
                                    b.CreateICmpEQ(owner,field(word,offsetof(native_poll_state,authenticated_ros_owner))));
                                auto* same_child=b.CreateICmpEQ(field(ptr,offsetof(native_poll_state,child)),
                                    field(ptr,offsetof(native_poll_state,authenticated_ros_child)));
                                ready=b.CreateAnd(ready,b.CreateAnd(valid_owner,same_child));
                            }
#endif
                        }
                        auto* acquire=::llvm::BasicBlock::Create(context,"threaded.poll.acquire",&function,slow);
                        b.CreateCondBr(ready,acquire,slow,likely);
                        b.SetInsertPoint(acquire);
                    }
                    auto* requested=b.CreateAlignedLoad(byte,plan.stop_byte,::llvm::Align{1u});
                    requested->setAtomic(::llvm::AtomicOrdering::Acquire);
                    requested->setVolatile(true);
                    b.CreateCondBr(b.CreateIsNull(requested),continued,slow,likely);
                    // splitBasicBlock already transferred the former incoming
                    // edge to slow. The success edge carries the same values.
                    for(auto& phi:continued->phis())phi.addIncoming(phi.getIncomingValueForBlock(slow),b.GetInsertBlock());
                    witnesses.try_emplace(requested,call);
                    room.instructions-=cost;
                    room.blocks-=block_cost;
                }
                return true;
            };
            // Prioritize all loop polls across the module first, then inline
            // post-bridge polls outside loops with remaining IR budget.
            for(auto& plan:plans)
                if(!emit_plan_sites(plan,plan.loop_sites))return;
            for(auto& plan:plans)
                if(!emit_plan_sites(plan,plan.bridge_sites))return;
        }
