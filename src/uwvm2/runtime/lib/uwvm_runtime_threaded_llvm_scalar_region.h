// The group pins this one software owner, its mmap reservation, tag directory
// and fair gate until all workers retire. The reader count belongs to the active
// worker and is never transferred to a different native or Wasm activation.
        using scalar_gate_type=::uwvm2::utils::mutex::rwlock_t;
        static void leave_scalar_region() noexcept
        {
            if(auto* e=active_; e && e->scalar_gate)
            {
                auto* gate=::std::exchange(e->scalar_gate,nullptr);
                gate->bits.fetch_sub(::uwvm2::utils::mutex::rwlock_reader_mask(),::std::memory_order_release);
            }
        }

        [[nodiscard]] static ::std::uintptr_t enter_scalar_region(native_poll_state const* state,
            ThreadedLlvmChild const* child,memory_type const* memory,memory_type* const* slot) noexcept
        {
            namespace mt=::uwvm2::extension::memtag;
            namespace locks=::uwvm2::utils::mutex;
            auto* e=active_;
            if(!e || e!=state || e->child!=child || stopped(*e) ||
               child->memories_.size()!=1u || slot!=&child->memories_[0] || *slot!=memory ||
               (child->module_->memory_checks_tags(0uz) && !mt::access_checks_enabled) ||
               mt::logging_requested() || mt::deferred_asynchronous_requested() || mt::hardware_checked_access_requested())return 0u;
            auto* gate=memory->memtag_shadow.shared_tag_gate_;
            if(!gate || e->scalar_gate)return 0u;
            auto old=gate->bits.load(::std::memory_order_relaxed);
            // Concurrent readers may change only the count between the load
            // and CAS. Use the refreshed word on a bounded retry. A writer,
            // cancellation, or an exhausted count still takes the slow path.
            for(unsigned attempt{}; attempt != 3u; ++attempt)
            {
                if((old&(locks::rwlock_writer_mask()|locks::rwlock_pending_mask())) ||
                   old>UINT_MAX-locks::rwlock_reader_mask())return 0u;
                if(gate->bits.compare_exchange_strong(old,old+locks::rwlock_reader_mask(),
                       ::std::memory_order_acquire,::std::memory_order_relaxed))
                {
                    e->scalar_gate=gate;
                    return 1u;
                }
                if(stopped(*e))return 0u;
            }
            return 0u;
        }

        static ::std::uintptr_t scalar_region_poll(::std::size_t function) noexcept
        { leave_scalar_region();return cancellation_poll(function); }
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
        static ::std::uintptr_t scalar_region_ros_poll(::std::size_t function,::std::uintptr_t token) noexcept
        { leave_scalar_region();return ros_cancellation_poll(function,token); }
#endif
        struct scalar_region_ir
        {
            ::llvm::Value *state{},*child{},*owner{},*slot{},*gate{},*held{},*stop{},*base{},*length{},*tags{},*entry_prefix{};
            ::llvm::AllocaInst* committed_prefix{};
            ::llvm::Function *enter{},*leave{};
            unsigned tag_start{};
        };

        static ::llvm::CallInst* scalar_region_call(::llvm::IRBuilder<>& b,::llvm::Function* fn,
            ::llvm::ArrayRef<::llvm::Value*> args={})
        {
            namespace emit=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details;
            return emit::apply_llvm_jit_calling_conv(b.CreateCall(fn,args),emit::get_llvm_jit_host_calling_conv());
        }

        static ::llvm::Value* scalar_writer_requested(::llvm::IRBuilder<>& b,::llvm::Value* gate)
        {
            namespace locks=::uwvm2::utils::mutex;
            static_assert(offsetof(scalar_gate_type,bits)==0);
            auto* bits=b.CreateAlignedLoad(b.getIntNTy(sizeof(unsigned)*CHAR_BIT),gate,::llvm::Align{alignof(::std::atomic_uint)});
            bits->setAtomic(::llvm::AtomicOrdering::Monotonic);
            bits->setMetadata("uwvm.memtag.readonly_poll",::llvm::MDNode::get(b.getContext(),{}));
            return b.CreateIsNotNull(b.CreateAnd(bits,locks::rwlock_pending_mask()|locks::rwlock_writer_mask()));
        }

        static ::llvm::Value* scalar_stop_requested(::llvm::IRBuilder<>& b,::llvm::Value* stop)
        {
            auto* load=b.CreateAlignedLoad(b.getInt8Ty(),stop,::llvm::Align{1u});
            load->setAtomic(::llvm::AtomicOrdering::Acquire);
            load->setMetadata("uwvm.memtag.readonly_poll",::llvm::MDNode::get(b.getContext(),{}));
            return b.CreateIsNotNull(load);
        }

        static ::llvm::LoadInst* acquire_scalar_length(::llvm::IRBuilder<>& b,::llvm::Value* length)
        {
            auto* word=b.getIntNTy(sizeof(::std::uintptr_t)*CHAR_BIT);
            auto* load=b.CreateAlignedLoad(word,length,::llvm::Align{alignof(::std::atomic_size_t)});
            load->setAtomic(::llvm::AtomicOrdering::Acquire);
            return load;
        }

        // The success edge of an exact cancellation poll has committed its
        // function, authenticated its ROS token and observed no rejection. The
        // current worker alone can change those fields. Inspect the original
        // control CFG before introducing the scalar and publication diamonds.
        struct scalar_poll_proof { bool published{}; ::llvm::CallInst* after{}; };
        static scalar_poll_proof scalar_poll_edges(::llvm::CallInst& call,::llvm::Function* poll,bool publication)
        {
            auto* block=call.getParent();
            auto* pred=block->getSinglePredecessor();
            if(!poll || !pred || pred==block)return {};
            auto* preceding=pred->getTerminator()->getPrevNode();
            if(auto* cmp=::llvm::dyn_cast_or_null<::llvm::ICmpInst>(preceding))preceding=cmp->getPrevNode();
            auto* before=::llvm::dyn_cast_or_null<::llvm::CallInst>(preceding);
            if(!before || before->getCalledFunction()!=poll || poll_continuation(*before)!=block)return {};
            auto const scope=fixed_poll_scope(*before);
            if(!scope.function || !scope.token || (publication && scope.token!=call.getArgOperand(0u)))return {};
            for(auto it=block->begin();it!=call.getIterator();++it)
                if(::llvm::isa<::llvm::CallBase>(*it))return {};
            auto* after=::llvm::dyn_cast_or_null<::llvm::CallInst>(call.getNextNode());
            if(!after || after->getCalledFunction()!=poll || fixed_poll_scope(*after)!=scope || !poll_continuation(*after))
                after=nullptr;
            return {publication,after};
        }

        // Keep the original post-call poll on every bridge return. Only the
        // native access or already-authenticated publication carries the prior
        // scope. Reader entry/release can change only the gate, and a scalar
        // MOV can change only guest bytes. The shared stop is live on both
        // paths. i686 benefits from testing both conditions in one branch.
        static void continue_scalar_poll(::llvm::CallInst& poll,::llvm::BasicBlock* fast,
            ::llvm::BasicBlock* bridge,::llvm::Value* stop)
        {
            auto* next=poll_continuation(poll);
            auto* join=poll.getParent();
            auto* checked=join->splitBasicBlock(poll.getIterator(),"tagged.poll.bridge");
            join->getTerminator()->eraseFromParent();
            ::llvm::IRBuilder<> b(join,join->begin());
            auto* proved=b.CreatePHI(b.getInt1Ty(),2u);
            proved->addIncoming(b.getTrue(),fast);
            proved->addIncoming(b.getFalse(),bridge);
            auto* likely=::llvm::MDBuilder{poll.getContext()}.createBranchWeights(2000u,1u);
            b.SetInsertPoint(join);
            if constexpr(native_object_arch==::llvm::Triple::x86)
            {
                auto* ready=b.CreateAnd(proved,b.CreateNot(scalar_stop_requested(b,stop)));
                b.CreateCondBr(ready,next,checked,likely);
            }
            else
            {
                auto* acquire=::llvm::BasicBlock::Create(poll.getContext(),"tagged.poll.acquire",poll.getFunction(),checked);
                b.CreateCondBr(proved,acquire,checked,likely);
                b.SetInsertPoint(acquire);
                b.CreateCondBr(b.CreateNot(scalar_stop_requested(b,stop)),next,checked,likely);
            }
            for(auto& phi:next->phis())phi.addIncoming(phi.getIncomingValueForBlock(checked),b.GetInsertBlock());
        }

#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
        static void inline_scalar_region_publication(::llvm::CallInst& call,scalar_region_ir const& r,scalar_poll_proof proof)
        {
            // publish_ros_provenance returns void. On an already authenticated
            // token valid_ros_provenance only reads the worker's cached child
            // and owner; accepts_ros_provenance then observes cancellation.
            // A missing or changed witness must execute the real publisher.
            auto* original=call.getParent();
            auto* slow=original->splitBasicBlock(call.getIterator(),"tagged.provenance.publish");
            auto* next=slow->splitBasicBlock(call.getNextNode()->getIterator(),"tagged.provenance.done");
            original->getTerminator()->eraseFromParent();
            ::llvm::IRBuilder<> b(original);
            ::llvm::Value* known=b.getTrue();
            if(!proof.published)
            {
                auto* word=b.getIntNTy(sizeof(::std::uintptr_t)*CHAR_BIT);
                auto field=[&](::llvm::Type* type,::std::size_t offset)
                { return b.CreateLoad(type,b.CreateConstGEP1_64(b.getInt8Ty(),r.state,offset),true); };
                auto* token=b.CreateAnd(call.getArgOperand(0u),::llvm::ConstantInt::get(word,~::std::uintptr_t{1u}));
                auto* owner=field(word,offsetof(native_poll_state,authenticated_ros_owner));
                auto* current=field(b.getPtrTy(),offsetof(native_poll_state,child));
                auto* authenticated=field(b.getPtrTy(),offsetof(native_poll_state,authenticated_ros_child));
                known=b.CreateAnd(b.CreateIsNotNull(token),b.CreateICmpEQ(token,owner));
                known=b.CreateAnd(known,b.CreateAnd(b.CreateICmpEQ(current,r.child),b.CreateICmpEQ(current,authenticated)));
                known=b.CreateAnd(known,b.CreateIsNull(field(b.getInt8Ty(),offsetof(native_poll_state,rejected))));
            }
            known=b.CreateAnd(known,b.CreateNot(scalar_stop_requested(b,r.stop)));
            b.CreateCondBr(known,next,slow,::llvm::MDBuilder{call.getContext()}.createBranchWeights(2000u,1u));
            if(proof.after)continue_scalar_poll(*proof.after,original,slow,r.stop);
        }
#endif

        // Accept only the private frame slot created by the v128 emitter.
        // A Wasm address, lane operation or other host pointer cannot select
        // the native destination. The declaration's native endpoint has
        // already been matched to the exact shared full-width specialization.
        static ::llvm::AllocaInst* simd_region_frame(::llvm::CallInst& call,bool store)
        {
            namespace emit=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details;
            auto* fn=call.getCalledFunction();
            auto* word=::llvm::IntegerType::get(call.getContext(),sizeof(::std::uintptr_t)*CHAR_BIT);
            auto* wide=::llvm::Type::getInt64Ty(call.getContext());
            auto* type=::llvm::FunctionType::get(::llvm::Type::getVoidTy(call.getContext()),
                {word,wide,wide,word,wide,word},false);
            auto const convention=emit::get_llvm_jit_host_calling_conv();
            if(!fn || !fn->isDeclaration() || fn->getFunctionType()!=type || call.getFunctionType()!=type ||
               fn->getCallingConv()!=convention || call.getCallingConv()!=convention || call.isTailCall())return nullptr;
            auto const* lane=::llvm::dyn_cast<::llvm::ConstantInt>(call.getArgOperand(4u));
            auto const* unused=::llvm::dyn_cast<::llvm::ConstantInt>(call.getArgOperand(store?5u:3u));
            if(!lane || !lane->isZero() || !unused || !unused->isZero())return nullptr;
            auto* cast=::llvm::dyn_cast<::llvm::PtrToIntInst>(call.getArgOperand(store?3u:5u));
            auto* frame=cast ? ::llvm::dyn_cast<::llvm::AllocaInst>(cast->getPointerOperand()) : nullptr;
            auto* vector=::llvm::FixedVectorType::get(::llvm::Type::getInt8Ty(call.getContext()),16u);
            return frame && frame->getFunction()==call.getFunction() && frame->isStaticAlloca() &&
                !frame->isArrayAllocation() && frame->getAllocatedType()==vector ? frame : nullptr;
        }

        // Each component is an unaligned, exact-width machine move. The caller
        // has checked the complete span under a single reader lease. Ordinary
        // Wasm shared data can tear; all SC atomics use a different emitter.
        static ::llvm::Value* move_scalar_region(::llvm::IRBuilder<>& b,::llvm::Value* at,
                                                 ::llvm::Type* bits,::llvm::Value* store=nullptr)
        {
            namespace emit=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details;
            auto mark_move = [&](::llvm::CallInst* ci) noexcept -> ::llvm::CallInst*
            {
                if(ci) { ci->setMetadata("uwvm.memtag.linear_data_move",::llvm::MDNode::get(b.getContext(),{})); }
                return ci;
            };
            if constexpr(sizeof(void*)==4u)
            {
                if(bits->isIntegerTy(64u))
                {
                    auto* upper=b.CreateConstGEP1_64(b.getInt8Ty(),at,4u);
                    auto* word=b.getInt32Ty();
                    if(store)
                    {
                        static_cast<void>(mark_move(emit::emit_threaded_scalar_move(b,at,word,b.CreateTrunc(store,word),true)));
                        return mark_move(emit::emit_threaded_scalar_move(b,upper,word,b.CreateTrunc(b.CreateLShr(store,32u),word),true));
                    }
                    auto* low=mark_move(emit::emit_threaded_scalar_move(b,at,word,nullptr,true));
                    auto* high=mark_move(emit::emit_threaded_scalar_move(b,upper,word,nullptr,true));
                    return b.CreateOr(b.CreateZExt(low,bits),b.CreateShl(b.CreateZExt(high,bits),32u));
                }
            }
            return mark_move(emit::emit_threaded_scalar_move(b,at,bits,store,true));
        }

        static void move_simd_region(::llvm::IRBuilder<>& b,::llvm::Value* shared,
            ::llvm::AllocaInst* frame,shared_scalar_shape shape)
        {
            namespace emit=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details;
            using code=emit::llvm_jit_simd_code;
            // Region admission proves little endian and provides native word
            // moves. Ordinary shared v128 accesses may tear. Keep all components
            // ordered under the same reader, including at a granule boundary.
            auto* bytes=frame->getAllocatedType();
            auto const op{static_cast<code>(shape.simd_op)};
            if(shape.store || op==code::v128_load)
            {
                if(shape.store)
                {
                    auto* vec=b.CreateAlignedLoad(bytes,frame,frame->getAlign());
                    if(auto* ci=emit::emit_threaded_scalar_move(b,shared,bytes,vec,true))
                    {
                        ci->setMetadata("uwvm.memtag.linear_data_move",::llvm::MDNode::get(b.getContext(),{}));
                        return;
                    }
                }
                else if(auto* vec=emit::emit_threaded_scalar_move(b,shared,bytes,nullptr,true))
                {
                    vec->setMetadata("uwvm.memtag.linear_data_move",::llvm::MDNode::get(b.getContext(),{}));
                    b.CreateAlignedStore(vec,frame,frame->getAlign());
                    return;
                }
                auto* half=b.getInt64Ty();
                auto* halves=::llvm::FixedVectorType::get(half,2u);
                ::llvm::Value* value=::llvm::PoisonValue::get(halves);
                if(shape.store)value=b.CreateBitCast(b.CreateAlignedLoad(bytes,frame,frame->getAlign()),halves);
                for(unsigned i{};i<2u;++i)
                {
                    auto* at=b.CreateConstGEP1_64(b.getInt8Ty(),shared,i*8u);
                    if(shape.store)static_cast<void>(move_scalar_region(b,at,half,b.CreateExtractElement(value,i)));
                    else value=b.CreateInsertElement(value,move_scalar_region(b,at,half),i);
                }
                if(!shape.store)b.CreateAlignedStore(b.CreateBitCast(value,bytes),frame,frame->getAlign());
                return;
            }
            // Narrower non-lane SIMD loads (1, 2, 4, or 8 bytes) read once under the
            // same reader lease and widen/splat/zero-extend into the v128 frame.
            ::llvm::Value* raw{};
            if(shape.bytes==1u)
            {
                auto* data_tbaa=emit::get_llvm_jit_tbaa_access_tag(b.getContext(),"uwvm.tbaa.linear_data");
                auto* load=b.CreateAlignedLoad(b.getInt8Ty(),shared,::llvm::Align{1u});
                load->setAtomic(::llvm::AtomicOrdering::Monotonic);
                load->setMetadata(::llvm::LLVMContext::MD_tbaa,data_tbaa);
                raw=load;
            }
            else
            {
                raw=move_scalar_region(b,shared,b.getIntNTy(shape.bytes*8u));
            }
            ::llvm::Value* vec{};
            switch(op)
            {
                case code::v128_load8_splat:
                case code::v128_load16_splat:
                case code::v128_load32_splat:
                case code::v128_load64_splat:
                    vec=b.CreateVectorSplat(16u/shape.bytes,raw);
                    break;
                case code::v128_load32_zero:
                case code::v128_load64_zero:
                {
                    auto* vty=::llvm::FixedVectorType::get(b.getIntNTy(shape.bytes*8u),16u/shape.bytes);
                    vec=b.CreateInsertElement(::llvm::Constant::getNullValue(vty),raw,b.getInt32(0u));
                    break;
                }
                case code::v128_load8x8_s:
                    vec=b.CreateSExt(b.CreateBitCast(raw,::llvm::FixedVectorType::get(b.getInt8Ty(),8u)),
                                     ::llvm::FixedVectorType::get(b.getInt16Ty(),8u));
                    break;
                case code::v128_load8x8_u:
                    vec=b.CreateZExt(b.CreateBitCast(raw,::llvm::FixedVectorType::get(b.getInt8Ty(),8u)),
                                     ::llvm::FixedVectorType::get(b.getInt16Ty(),8u));
                    break;
                case code::v128_load16x4_s:
                    vec=b.CreateSExt(b.CreateBitCast(raw,::llvm::FixedVectorType::get(b.getInt16Ty(),4u)),
                                     ::llvm::FixedVectorType::get(b.getInt32Ty(),4u));
                    break;
                case code::v128_load16x4_u:
                    vec=b.CreateZExt(b.CreateBitCast(raw,::llvm::FixedVectorType::get(b.getInt16Ty(),4u)),
                                     ::llvm::FixedVectorType::get(b.getInt32Ty(),4u));
                    break;
                case code::v128_load32x2_s:
                    vec=b.CreateSExt(b.CreateBitCast(raw,::llvm::FixedVectorType::get(b.getInt32Ty(),2u)),
                                     ::llvm::FixedVectorType::get(b.getInt64Ty(),2u));
                    break;
                case code::v128_load32x2_u:
                    vec=b.CreateZExt(b.CreateBitCast(raw,::llvm::FixedVectorType::get(b.getInt32Ty(),2u)),
                                     ::llvm::FixedVectorType::get(b.getInt64Ty(),2u));
                    break;
                default:
                    ::fast_io::fast_terminate();
            }
            b.CreateAlignedStore(b.CreateBitCast(vec,bytes),frame,frame->getAlign());
        }

        static void emit_scalar_region_access(::llvm::CallInst& call,scalar_region_ir const& r,
            shared_scalar_layout layout,shared_scalar_shape shape,::llvm::CallInst* post_poll,::llvm::AllocaInst* frame,
            bool continued=false,bool split_two_granule=true)
        {
            namespace emit=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details;
            auto* entry=call.getParent();
            auto* slow=entry->splitBasicBlock(call.getIterator(),"tagged.scalar.bridge");
            auto* done=slow->splitBasicBlock(call.getNextNode()->getIterator(),"tagged.scalar.done");
            auto block=[&](char const* name){return ::llvm::BasicBlock::Create(call.getContext(),name,call.getFunction(),slow);};
            bool const need_lease{r.tags && !continued};
            auto* lease=need_lease ? block("tagged.scalar.lease") : nullptr;
            auto* claim=need_lease ? block("tagged.scalar.claim") : nullptr;
            auto* effect=block("tagged.scalar.effect");
            bool const check_site_tags{r.tags != nullptr &&
                (shape.store || !::uwvm2::extension::memtag::store_only_requested() ||
                 ::uwvm2::extension::memtag::logging_requested())};
            auto* tags=check_site_tags ? block("tagged.scalar.tags") : effect;
            auto* target_after_bounds=need_lease ? lease : tags;
            auto* likely=::llvm::MDBuilder{call.getContext()}.createBranchWeights(2000u,1u);
            entry->getTerminator()->eraseFromParent();
            ::llvm::IRBuilder<> b(entry);
            auto* byte=b.getInt8Ty();
            auto* word=b.getIntNTy(sizeof(::std::uintptr_t)*CHAR_BIT);
            auto* raw=call.getArgOperand(2u);
            auto* offset=b.CreateAdd(b.CreateAnd(raw,b.getInt64(layout.mask)),call.getArgOperand(1u),"",true);
            auto* end=b.CreateAdd(offset,b.getInt64(shape.bytes),"",true);
            auto* live=r.entry_prefix ? r.entry_prefix : (r.committed_prefix ? static_cast<::llvm::Value*>(b.CreateLoad(word,r.committed_prefix)) : static_cast<::llvm::Value*>(acquire_scalar_length(b,r.length)));
            auto* fits=b.CreateICmpULE(end,b.CreateZExtOrTrunc(live,b.getInt64Ty()));
            if(continued)
            {
                ::llvm::Value* ready{fits};
                if(r.tags)
                {
                    // Re-verify the reader lease is still held (if an earlier
                    // access in this block fell back to slow, r.held is null).
                    auto* held_val=b.CreateLoad(b.getPtrTy(),r.held);
                    held_val->setMetadata("uwvm.memtag.threaded_held_load",::llvm::MDNode::get(b.getContext(),{}));
                    held_val->setMetadata(::llvm::LLVMContext::MD_tbaa,emit::get_llvm_jit_tbaa_access_tag(b.getContext(),"uwvm.tbaa.threaded_held"));
                    ready=b.CreateAnd(fits,b.CreateICmpEQ(held_val,r.gate));
                }
                b.CreateCondBr(ready,target_after_bounds,slow,likely);
            }
            else
            {
                auto* stop=b.CreateAlignedLoad(byte,r.stop,::llvm::Align{1u});
                stop->setAtomic(::llvm::AtomicOrdering::Acquire);
                stop->setMetadata("uwvm.memtag.readonly_poll",::llvm::MDNode::get(b.getContext(),{}));
                auto* ready=b.CreateAnd(b.CreateIsNull(stop),fits);
                if(r.tags)ready=b.CreateAnd(ready,b.CreateNot(scalar_writer_requested(b,r.gate)));
                b.CreateCondBr(ready,target_after_bounds,slow,likely);
            }
            if(r.committed_prefix)
            {
                // A miss, including the first use of newly grown memory, still
                // runs the complete bridge. Refresh only on its return.
                b.SetInsertPoint(slow->getTerminator());
                b.CreateStore(acquire_scalar_length(b,r.length),r.committed_prefix);
            }
            if(r.tags)
            {
                if(need_lease)
                {
                    b.SetInsertPoint(lease);
                    auto* held_val=b.CreateLoad(b.getPtrTy(),r.held);
                    held_val->setMetadata("uwvm.memtag.threaded_held_load",::llvm::MDNode::get(b.getContext(),{}));
                    held_val->setMetadata(::llvm::LLVMContext::MD_tbaa,emit::get_llvm_jit_tbaa_access_tag(b.getContext(),"uwvm.tbaa.threaded_held"));
                    b.CreateCondBr(b.CreateICmpEQ(held_val,r.gate),tags,claim,likely);
                    b.SetInsertPoint(claim);
                    auto* acquired=scalar_region_call(b,r.enter,{r.state,r.child,r.owner,r.slot});
                    acquired->addFnAttr(::llvm::Attribute::Cold);
                    b.CreateCondBr(b.CreateIsNotNull(acquired),tags,slow,likely);
                }
                if(check_site_tags)
                {
                b.SetInsertPoint(tags);
                auto* shadow_tbaa=emit::get_llvm_jit_tbaa_access_tag(call.getContext(),"uwvm.tbaa.memtag_shadow");
                auto* shifted_raw=b.CreateLShr(raw,r.tag_start);
                if(auto* shift=::llvm::dyn_cast<::llvm::BinaryOperator>(shifted_raw))
                {
                    call.getModule()->getOrInsertNamedMetadata("uwvm.memtag.extract");
                    shift->setMetadata("uwvm.memtag.extract", ::llvm::MDNode::get(call.getContext(), {}));
                }
                auto* expected=b.CreateAnd(b.CreateTrunc(shifted_raw,byte),b.getInt8(15u));
                auto load_tag=[&](::llvm::Value* position)
                {
                    auto* index=b.CreateLShr(b.CreateZExtOrTrunc(position,word),4u);
                    auto* loaded=b.CreateAlignedLoad(byte,b.CreateGEP(byte,r.tags,index),::llvm::Align{1u});
                    loaded->setMetadata(::llvm::LLVMContext::MD_tbaa,shadow_tbaa);
                    return loaded;
                };
                auto* first_tag=load_tag(offset);
                bool needs_second{shape.bytes>1u};
                if(needs_second)
                {
                    constexpr auto granule=::uwvm2::extension::memtag::granule_size;
                    auto const known=::llvm::computeKnownBits(offset,call.getModule()->getDataLayout());
                    auto const last_start=known.getMaxValue().getZExtValue() & (granule-1u);
                    needs_second=(last_start+shape.bytes>granule);
                }
                if(needs_second)
                {
                    if(split_two_granule)
                    {
                        auto* tags2=block("tagged.scalar.tags2");
                        b.CreateCondBr(b.CreateICmpEQ(first_tag,expected),tags2,slow,likely);
                        b.SetInsertPoint(tags2);
                        auto* last_tag=load_tag(b.CreateAdd(offset,b.getInt64(shape.bytes-1u),"",true));
                        b.CreateCondBr(b.CreateICmpEQ(last_tag,expected),effect,slow,likely);
                    }
                    else
                    {
                        auto* last_tag=load_tag(b.CreateAdd(offset,b.getInt64(shape.bytes-1u),"",true));
                        auto* match=b.CreateICmpEQ(b.CreateOr(b.CreateXor(first_tag,expected),b.CreateXor(last_tag,expected)),b.getInt8(0u));
                        b.CreateCondBr(match,effect,slow,likely);
                    }
                }
                else
                {
                    b.CreateCondBr(b.CreateICmpEQ(first_tag,expected),effect,slow,likely);
                }
                }
            }
            b.SetInsertPoint(effect);
            auto* at=b.CreateGEP(byte,r.base,b.CreateZExtOrTrunc(offset,word));
            if(frame)
            {
                // The complete SIMD interval and both endpoint granules
                // have passed under this reader lease before the first effect.
                move_simd_region(b,at,frame,shape);
                b.CreateBr(done);
                if(post_poll)continue_scalar_poll(*post_poll,effect,slow,r.stop);
                return;
            }
            auto* bits=b.getIntNTy(shape.bytes*8u);
            ::llvm::Value* value=shape.store ? b.CreateTruncOrBitCast(call.getArgOperand(3u),bits) : nullptr;
            // The same admitted x86 MOV as ordinary shared Wasm only touches
            // the proved span. Qualification below excludes unsupported targets.
            if(shape.bytes==1u)
            {
                auto* data_tbaa=emit::get_llvm_jit_tbaa_access_tag(call.getContext(),"uwvm.tbaa.linear_data");
                if(shape.store)
                {
                    auto* st=b.CreateAlignedStore(value,at,::llvm::Align{1u});
                    st->setAtomic(::llvm::AtomicOrdering::Monotonic);
                    st->setMetadata(::llvm::LLVMContext::MD_tbaa,data_tbaa);
                }
                else
                {
                    auto* load=b.CreateAlignedLoad(byte,at,::llvm::Align{1u});
                    load->setAtomic(::llvm::AtomicOrdering::Monotonic);
                    load->setMetadata(::llvm::LLVMContext::MD_tbaa,data_tbaa);
                    value=load;
                }
            }
            else
            {
                auto* move=move_scalar_region(b,at,bits,value);
                if(!shape.store)value=move;
            }
            auto* result=shape.store ? static_cast<::llvm::Value*>(b.getInt64(0u)) :
                b.CreateZExtOrTrunc(b.CreateIntCast(value,b.getIntNTy(shape.result_bits),shape.sign),b.getInt64Ty());
            b.CreateBr(done);
            if(!call.use_empty())
            {
                b.SetInsertPoint(done,done->begin());
                auto* phi=b.CreatePHI(b.getInt64Ty(),2u);
                call.replaceAllUsesWith(phi);phi->addIncoming(&call,slow);phi->addIncoming(result,effect);
            }
            if(post_poll)continue_scalar_poll(*post_poll,effect,slow,r.stop);
        }

        [[nodiscard]] bool inline_scalar_regions(::llvm::Module& module,
            ::llvm::DenseMap<::llvm::Function*,shared_scalar_shape> const& declarations,
            ::uwvm2::runtime::wasm_threads::threaded_llvm_module_limits room,bool& attempted,bool relocated)
        {
            namespace emit=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details;
            auto& context=module.getContext();
            ::llvm::IRBuilder<> types(context);
            auto* ptr=types.getPtrTy();
            auto* word=types.getIntNTy(sizeof(::std::uintptr_t)*CHAR_BIT);
            // No region may be emitted without the exact-width data primitive.
            if(!emit::threaded_scalar_move(word,false,true) || memories_.size()!=1u ||
               externals_.size()+6u>=256u)return false;
            auto declare=[&](char const* name,::llvm::FunctionType* signature,::std::uintptr_t address)
            {
                if(module.getNamedValue(name))return static_cast<::llvm::Function*>(nullptr);
                auto* f=::llvm::Function::Create(signature,::llvm::Function::ExternalLinkage,name,module);
                f->addFnAttr(::llvm::Attribute::NoUnwind);
                emit::apply_llvm_jit_host_calling_conv(*f);
                return add_external(*f,address) ? f : nullptr;
            };
            scalar_region_ir r{};
            ::llvm::Function* state_fn{};
            auto* poll=module.getFunction(poll_name);
            ::llvm::Function* ros_poll{};
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
            ros_poll=module.getFunction(ros_poll_name);
            ::llvm::Function* publisher{};
            for(auto const& bridge:emitted_bridges_)
                if(bridge.original==address(&llvm_jit_publish_ros_provenance))
                    for(auto const& mapping:externals_)
                        if(mapping.address==address(&publish_ros_provenance) && mapping.name==bridge.declaration->getName())
                            publisher=bridge.declaration;
#endif
            auto is_poll=[&](::llvm::CallInst const& c)
            {
                auto* target=c.getCalledFunction();
                return target && (target==poll
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
                    || target==ros_poll
#endif
                );
            };
            // These are the only real calls whose native success edge the
            // later cancellation pass can bypass. Release on the actual call,
            // before ROS authentication, failure reporting or cancellation.
            for(auto& binding:externals_)
            {
                if(binding.name==poll_name && binding.address==address(&cancellation_poll))binding.address=address(&scalar_region_poll);
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
                if(binding.name==ros_poll_name && binding.address==address(&ros_cancellation_poll))binding.address=address(&scalar_region_ros_poll);
#endif
            }
            for(auto& function:module)
            {
                if(function.isDeclaration())continue;
                struct site { ::llvm::CallInst* call;shared_scalar_layout layout;shared_scalar_shape shape;
                    ::llvm::CallInst* post;::llvm::AllocaInst* frame;bool continued; };
                ::llvm::SmallVector<site,16> sites;
                ::llvm::SmallVector<::llvm::Instruction*,32> hot_boundaries,cold_boundaries,checkpoints;
                ::llvm::SmallVector<::std::pair<::llvm::CallInst*,scalar_poll_proof>,16> publications;
                ::llvm::DenseMap<::llvm::BasicBlock*,unsigned> order;
                unsigned rank{};
                ::std::size_t proved_polls{};
                ::std::size_t simd_instructions{};
                ::std::size_t continued_sites{};
                ::std::size_t two_granule_sites{};
                ::llvm::ReversePostOrderTraversal<::llvm::Function*> reachable{&function};
                for(auto* block:reachable)order.try_emplace(block,rank++);
                for(auto* current:reachable)
                {
                    auto& block=*current;
                    auto const previous_sites=sites.size();
                    bool block_has_prior_site{};
                    for(auto& inst:block)
                    {
                        if(auto* call=::llvm::dyn_cast<::llvm::CallInst>(&inst))
                        {
                            if(is_poll(*call)){block_has_prior_site=false;continue;}
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
                            if(publisher && call->getCalledFunction()==publisher && !call->isMustTailCall() &&
                               call->getType()->isVoidTy() && call->arg_size()==1u && call->getArgOperand(0u)->getType()==word)
                            {
                                hot_boundaries.push_back(call);
                                auto const proof=scalar_poll_edges(*call,ros_poll,true);
                                publications.emplace_back(call,proof);
                                proved_polls+=proof.after!=nullptr;
                                block_has_prior_site=false;
                                continue;
                            }
#endif
                            auto it=declarations.find(call->getCalledFunction());
                            if(it==declarations.end()){hot_boundaries.push_back(call);block_has_prior_site=false;continue;}
                            auto* frame=it->second.result_bits==128u ? simd_region_frame(*call,it->second.store) : nullptr;
                            if(it->second.result_bits==128u && !frame){hot_boundaries.push_back(call);block_has_prior_site=false;continue;}
                            auto layout=shared_scalar_owner(*call,it->second,false,relocated);
                            if(layout.owner_slot==&memories_[0])
                            {
                                // Site fallback calls live inside the cold slow
                                // block and release unconditionally without extra blocks.
                                cold_boundaries.push_back(call);
                                auto* post=scalar_poll_edges(*call,ros_poll,false).after;
                                sites.push_back({call,layout,it->second,post,frame,block_has_prior_site});
                                continued_sites+=block_has_prior_site;
                                two_granule_sites+=(it->second.bytes>1u);
                                block_has_prior_site=(post==nullptr);
                                if(frame)simd_instructions+=sizeof(void*)==4u ? 80u : 64u;
                                proved_polls+=post!=nullptr;
                            }
                            else { hot_boundaries.push_back(call); block_has_prior_site=false; }
                        }
                        else if(::llvm::isa<::llvm::CallBase>(inst))
                        {
                            block_has_prior_site=false;
                        }
                        else if(inst.isTerminator() && !inst.getNumSuccessors() && !block.getTerminatingMustTailCall())
                            hot_boundaries.push_back(&inst);
                    }
                    // Every reachable cycle has a non-increasing RPO edge,
                    // even with multiple loop entries. An admitted access on
                    // this block already tests for a waiting writer, releasing
                    // the reader lease on its slow path. Keep an explicit
                    // checkpoint on backedges without such an access.
                    if(sites.size()==previous_sites)
                        for(auto* next: ::llvm::successors(current))
                            if(order.lookup(next)<=order.lookup(current))
                            {
                                checkpoints.push_back(&*block.getFirstInsertionPt());
                                break;
                            }
                }
                if(sites.empty())continue;
                constexpr bool cache_committed_prefix=false;
                bool const checked_tags{module_->memory_checks_tags(0uz)};
                auto const prefix_instructions=cache_committed_prefix ? sites.size()*2u+3u : 0u;
                auto const site_insns=sites.size()*(sizeof(void*)==4u ? 58u : 50u) - continued_sites*(checked_tags ? 7u : 10u);
                auto const base_site_blocks=checked_tags ? (sites.size()*6u - continued_sites*2u) : (sites.size()*3u);
                auto const boundary_insns=checked_tags ? (hot_boundaries.size()*5u + cold_boundaries.size()) : 0u;
                auto const boundary_blocks=checked_tags ? (hot_boundaries.size()*2u) : 0u;
                auto const instructions=site_insns+simd_instructions+boundary_insns+checkpoints.size()*8u+publications.size()*24u+proved_polls*6u+16u+prefix_instructions;
                auto const base_blocks=base_site_blocks+boundary_blocks+checkpoints.size()*2u+publications.size()*2u+proved_polls*2u;
                bool const split_two_granule{checked_tags && base_blocks + two_granule_sites <= room.blocks};
                constexpr ::std::size_t max_function_region_blocks{sizeof(void*) == 4u ? 2048uz : 16384uz};
                auto const blocks=base_blocks + (split_two_granule ? two_granule_sites : 0u);
                if(blocks>max_function_region_blocks || instructions>room.instructions || blocks>room.blocks)continue;
                room.instructions-=instructions;room.blocks-=blocks;
                if(!state_fn)
                {
                    state_fn=declare("uwvm.threaded.scalar.state.v1",::llvm::FunctionType::get(ptr,{word},false),address(&current_shared_scalar_state));
                    r.enter=declare("uwvm.threaded.scalar.enter.v1",::llvm::FunctionType::get(word,{ptr,ptr,ptr,ptr},false),address(&enter_scalar_region));
                    r.leave=declare("uwvm.threaded.scalar.leave.v1",::llvm::FunctionType::get(types.getVoidTy(),false),address(&leave_scalar_region));
                    if(!state_fn || !r.enter || !r.leave)return true;
                    r.enter->addFnAttr(::llvm::Attribute::Cold);
                    r.enter->addFnAttr("uwvm.memtag.threaded_scalar_enter");
                    r.leave->addFnAttr(::llvm::Attribute::Cold);
                    r.leave->addFnAttr("uwvm.memtag.threaded_scalar_leave");
                }
                auto& entry=function.getEntryBlock();
                ::llvm::IRBuilder<> b(&entry,entry.getFirstInsertionPt());
                object_emission objects{*this,true};
                auto const prefix=emit::get_llvm_runtime_module_symbol_prefix(*module_);
                auto bind=[&](auto pointer,::uwvm2::utils::container::u8string_view suffix) -> ::llvm::Value*
                {
                    if(!relocated)
                        return b.CreateIntToPtr(::llvm::ConstantInt::get(word,address(pointer)),ptr);
                    auto const name=::uwvm2::utils::container::u8concat_uwvm(prefix,suffix);
                    ::uwvm2::utils::container::u8string_view const semantic{name.data(),name.size()};
                    return object_emission::bind(&objects,b,address(pointer),semantic);
                };
                auto* mod=bind(module_,u8"_runtime_module");
                r.child=bind(this,u8"_threaded_child");
                r.owner=bind(memories_[0],u8"_memory_0_native_memory");
                r.slot=bind(&memories_[0],u8"_threaded_memory0_owner_slot");
                if(!mod || !r.child || !r.owner || !r.slot)return true;
                r.state=scalar_region_call(b,state_fn,{b.CreatePtrToInt(mod,word)});
                auto field=[&](::llvm::Value* p,::std::size_t offset){return b.CreateConstGEP1_64(b.getInt8Ty(),p,offset);};
                r.held=field(r.state,offsetof(native_poll_state,scalar_gate));
                r.stop=b.CreateLoad(ptr,field(r.state,offsetof(native_poll_state,stop_byte)));
                auto const layout=sites.front().layout;
                r.gate=b.CreateLoad(ptr,field(r.owner,layout.gate));
                r.length=b.CreateLoad(ptr,field(r.owner,layout.length));
                r.entry_prefix=acquire_scalar_length(b,r.length);
                if constexpr(cache_committed_prefix)
                {
                    // The group pins this shared definition until the worker
                    // retires. Grow publishes data and shadow before the new
                    // extent. An acquired prefix remains committed for this
                    // invocation, independently of its reader leases.
                    r.committed_prefix=b.CreateAlloca(word,nullptr,"tagged.committed.prefix");
                    b.CreateStore(acquire_scalar_length(b,r.length),r.committed_prefix);
                }
                r.base=b.CreateLoad(ptr,field(r.owner,layout.base));
                if(module_->memory_checks_tags(0uz))
                {
                    auto const& shadow=memories_[0]->memtag_shadow;
                    r.tags=b.CreateLoad(ptr,field(r.owner,address(&shadow.data_)-address(memories_[0])));
                    r.tag_start=shadow.tag_start_bit();
                }
                if(r.tags)
                {
                    for(auto* at:checkpoints)
                    {
                        b.SetInsertPoint(at);
                        auto* requested=scalar_writer_requested(b,r.gate);
                        auto* then=::llvm::SplitBlockAndInsertIfThen(requested,at,false,
                            ::llvm::MDBuilder{context}.createBranchWeights(1u,2000u));
                        b.SetInsertPoint(then);scalar_region_call(b,r.leave);
                    }
                }
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
                for(auto const& [publication,proof]:publications)inline_scalar_region_publication(*publication,r,proof);
#endif
                for(auto const& s:sites)emit_scalar_region_access(*s.call,r,s.layout,s.shape,s.post,s.frame,s.continued,split_two_granule);
                // The original scalar calls are now cold edges. A failing
                // proof drops the lease before the complete diagnostic bridge.
                if(r.tags)
                {
                    auto* const cold_rel{::llvm::MDBuilder{context}.createBranchWeights(1u,2000u)};
                    for(auto* at:hot_boundaries)
                    {
                        b.SetInsertPoint(at);
                        auto* held_load=b.CreateLoad(ptr,r.held);
                        held_load->setMetadata("uwvm.memtag.threaded_held_load",::llvm::MDNode::get(context,{}));
                        held_load->setMetadata(::llvm::LLVMContext::MD_tbaa,emit::get_llvm_jit_tbaa_access_tag(context,"uwvm.tbaa.threaded_held"));
                        auto* active_lease=b.CreateIsNotNull(held_load);
                        auto* then=::llvm::SplitBlockAndInsertIfThen(active_lease,at,false,cold_rel);
                        b.SetInsertPoint(then);
                        auto* rel=scalar_region_call(b,r.leave);
                        rel->addFnAttr(::llvm::Attribute::Cold);
                    }
                    for(auto* at:cold_boundaries)
                    {
                        b.SetInsertPoint(at);
                        auto* rel=scalar_region_call(b,r.leave);
                        rel->addFnAttr(::llvm::Attribute::Cold);
                    }
                }
                attempted=true;
            }
            return state_fn!=nullptr;
        }
