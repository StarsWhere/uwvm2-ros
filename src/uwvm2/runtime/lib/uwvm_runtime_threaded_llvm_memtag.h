// ThreadedLlvmChild private MTE bridges. Every owner is reauthenticated
// against this actual ChildLease; no ordinary runtime-global trap is called.
// Pins and memory guards end before diagnostics or group cancellation.
        static void memtag_trap(::std::size_t memory_index,::std::uint64_t pointer,
            ::std::uint64_t granule,::std::uint32_t pointer_tag,::std::uint32_t allocation_tag) noexcept
        {
            if(stopped())return;
            bool owned{};
            for(auto* memory:active_->child->memories_)
                owned|=memory!=nullptr&&memory->diagnostic_owner_memory_index==memory_index;
            if(!owned||pointer_tag>15u||allocation_tag>15u)
            {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return;}
            print_memtag_fault(memory_index,pointer,granule,pointer_tag,allocation_tag);
#if defined(UWVM_ROS_ZERO_HOST_DEFAULTS)
            namespace crash=::uwvm2::runtime::diagnostic::crash;
            crash::memory_detail const evidence{memory_index,pointer,granule,pointer_tag,allocation_tag};
            // The entry and post-call probes retain the faulting Wasm function.
            crash::report(crash::category::memtag,"memory tag mismatch",2u,
                active_->child->module_index_,active_->function,UINT64_MAX,&evidence);
#endif
            fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::memtag_violation));
        }
        static void memtag_access_failure(memory_type const& memory,::std::uint64_t pointer,
            ::uwvm2::extension::memtag::access_result const& result) noexcept
        {
            namespace mt=::uwvm2::extension::memtag;
            if(result.error==mt::access_error::tag_mismatch)
                memtag_trap(memory.diagnostic_owner_memory_index,pointer,result.mismatch_granule,
                    result.pointer_tag,result.allocation_tag);
            else fail(static_cast<::std::uint32_t>(result.error==mt::access_error::out_of_bounds?
                llvm_jit_trap_kind::memory_out_of_bounds:llvm_jit_trap_kind::runtime_invariant_failure));
        }
        [[nodiscard]] static bool memtag_u32(::std::uint64_t value) noexcept
        {
            if(value<=UINT32_MAX)return true;
            fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return false;
        }
        [[nodiscard]] static memory_type* actual_tagged_memory(::std::uintptr_t owner) noexcept
        {
            auto* e=active_;
            if(e==nullptr)return nullptr;
            if(e->lease==nullptr||e->child==nullptr||!e->lease->owns_current_native_thread()||
               ::std::addressof(e->lease->world())!=e->child->world_.get()||
               ::std::addressof(e->lease->admission())!=::std::addressof(e->child->world_->admission()))
            {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return nullptr;}
            auto* memory=actual_memory(owner);
            if(memory==nullptr||stopped())return nullptr;
            if(!memory_geometry(*memory,[&]<typename Address,bool Shared>() noexcept
                {return ::uwvm2::runtime::memtag::details::configured<Address,Shared>(*memory);}))
            {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return nullptr;}
            return memory;
        }
        template<unsigned ResultBits,::std::size_t Bytes,bool Signed,bool Store>
        [[nodiscard]] static ::std::uint64_t memtag_scalar(::std::uintptr_t owner,
            ::std::uint64_t offset,::std::uint64_t pointer,::std::uint64_t input) noexcept
        {
            namespace emit=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details;
            auto* memory=actual_tagged_memory(owner);if(memory==nullptr)return 0u;
            auto const result=memory_geometry(*memory,[&]<typename Address,bool Shared>() noexcept
            {return emit::llvm_jit_memtag_scalar_access<Address,Shared,ResultBits,Bytes,Signed,Store>(*memory,offset,pointer,input);});
            if(!result.access){memtag_access_failure(*memory,pointer,result.access);return 0u;}
            return result.value;
        }
        [[nodiscard]] static ::std::uint64_t memtag_atomic(::std::uintptr_t owner,
            ::std::uint64_t offset,::std::uint64_t pointer,::std::uint64_t input,
            ::std::uint64_t expected,::std::uint64_t opcode) noexcept
        {
            namespace emit=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details;
            auto* memory=actual_tagged_memory(owner);if(memory==nullptr)return 0u;
            if(opcode<0x10u||opcode>0x4eu)
            {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return 0u;}
            auto const result=memory_geometry(*memory,[&]<typename Address,bool Shared>() noexcept
            {return emit::llvm_jit_memtag_atomic_access<Address,Shared>(*memory,offset,pointer,input,expected,opcode);});
            if(!result.access){memtag_access_failure(*memory,pointer,result.access);return 0u;}
            if(result.unaligned){fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::unaligned_atomic));return 0u;}
            return result.value;
        }
        template<::uwvm2::extension::memtag::opcode Operation>
        [[nodiscard]] static ::std::uint64_t memtag_operation(::std::uintptr_t owner,
            ::std::uint64_t first,::std::uint64_t second,::std::uint64_t third,::std::uint64_t fourth) noexcept
        {
            namespace mt=::uwvm2::extension::memtag;
            auto* memory=actual_memory(owner);
            if(memory==nullptr||stopped())return 0u;
            constexpr auto descriptor=mt::find_instruction(static_cast<unsigned>(Operation));
            static_assert(descriptor!=nullptr&&Operation!=mt::opcode::add);
            return memory_geometry(*memory,[&]<typename Address,bool Shared>() noexcept -> ::std::uint64_t
            {
                ::std::array<Address,4u> arguments{static_cast<Address>(first),static_cast<Address>(second),static_cast<Address>(third),static_cast<Address>(fourth)};
                // The Wasm instruction is already fixed at this call site.
                // Keep it constant through the exclusive lifecycle transition.
                constexpr auto selected{[] {
                    if constexpr(Shared && mt::is_allocation_operation(Operation))
                        return ::std::integral_constant<mt::opcode,Operation>{};
                    else return Operation;
                }()};
                auto const result=::uwvm2::runtime::memtag::execute<true,Address,Shared>(*memory,selected,
                    ::std::span<Address const>{arguments.data(),descriptor->operand_count});
                if(!result)
                {
                    if(result.operation.error==mt::operation_error::memory_access)memtag_access_failure(*memory,first,result.operation.access);
                    else fail(static_cast<::std::uint32_t>(mt::is_allocation_rejection(result.operation.error) ?
                        llvm_jit_trap_kind::memtag_allocation_rejected : llvm_jit_trap_kind::runtime_invariant_failure));
                    return 0u;
                }
                return result.operation.value;
            });
        }

        template<::uwvm2::extension::memtag::opcode Operation>
        [[nodiscard]] static ::std::uint64_t memtag_shared64_operation(::std::uintptr_t owner,
            ::std::uint64_t first,::std::uint64_t second,::std::uint64_t third,::std::uint64_t fourth) noexcept
        {
            namespace mt=::uwvm2::extension::memtag;
            static_assert(Operation==mt::opcode::claim || Operation==mt::opcode::claimz ||
                          Operation==mt::opcode::reserve || Operation==mt::opcode::activate ||
                          Operation==mt::opcode::release);
            if constexpr(memory_type::can_mmap)
            {
                auto* const e=active_;
                if(e!=nullptr && !stopped(*e) && e->child!=nullptr && e->child->memories_.size()==1u) [[likely]]
                {
                    auto* const memory=e->child->memories_[0];
                    if(reinterpret_cast<::std::uintptr_t>(memory)==owner &&
                       !mt::logging_requested() && !mt::deferred_asynchronous_requested() &&
                       !mt::hardware_checked_access_requested() &&
                       !memory->memtag_shadow.hardware_selected() &&
                       memory->memtag_shadow.enabled() &&
                       memory->memtag_shadow.shared() &&
                       memory->memtag_shadow.ignored_bits()==16u &&
                       memory->memtag_shadow.tag_start_bit()==60u &&
                       memory->memtag_shadow.width()==mt::address_width::i64 &&
                       memory->memory_begin!=nullptr && memory->memory_length_p!=nullptr) [[likely]]
                    {
                        ::std::uint64_t value{};
                        if(second==mt::granule_size)
                        {
                            if(::uwvm2::runtime::memtag::try_leaf_adm16_shared_one_granule<Operation>(*memory,first,value)) [[likely]]
                            { return value; }
                        }
                        else if(second<=mt::granule_size*32u)
                        {
                            if(::uwvm2::runtime::memtag::try_leaf_adm16_shared_allocation<Operation>(*memory,first,second,value)) [[likely]]
                            { return value; }
                        }
                    }
                }
            }
            return memtag_operation<Operation>(owner,first,second,third,fourth);
        }

#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
        template<::uwvm2::extension::memtag::opcode Operation>
        [[nodiscard,gnu::target("bmi2,popcnt")]] static ::std::uint64_t memtag_shared64_operation_bmi2(::std::uintptr_t owner,
            ::std::uint64_t first,::std::uint64_t second,::std::uint64_t third,::std::uint64_t fourth) noexcept
        {
            namespace mt=::uwvm2::extension::memtag;
            static_assert(Operation==mt::opcode::claim || Operation==mt::opcode::claimz ||
                          Operation==mt::opcode::reserve);
            if constexpr(memory_type::can_mmap)
            {
                auto* const e=active_;
                if(e!=nullptr && !stopped(*e) && e->child!=nullptr && e->child->memories_.size()==1u) [[likely]]
                {
                    auto* const memory=e->child->memories_[0];
                    if(reinterpret_cast<::std::uintptr_t>(memory)==owner &&
                       !mt::logging_requested() && !mt::deferred_asynchronous_requested() &&
                       !mt::hardware_checked_access_requested() &&
                       !memory->memtag_shadow.hardware_selected() &&
                       memory->memtag_shadow.enabled() &&
                       memory->memtag_shadow.shared() &&
                       memory->memtag_shadow.ignored_bits()==16u &&
                       memory->memtag_shadow.tag_start_bit()==60u &&
                       memory->memtag_shadow.width()==mt::address_width::i64 &&
                       memory->memory_begin!=nullptr && memory->memory_length_p!=nullptr) [[likely]]
                    {
                        ::std::uint64_t value{};
                        if(second==mt::granule_size)
                        {
                            if(::uwvm2::runtime::memtag::try_leaf_adm16_shared_one_granule_bmi2<Operation>(*memory,first,value)) [[likely]]
                            { return value; }
                        }
                        else if(second<=mt::granule_size*32u)
                        {
                            if(::uwvm2::runtime::memtag::try_leaf_adm16_shared_allocation_bmi2<Operation>(*memory,first,second,value)) [[likely]]
                            { return value; }
                        }
                    }
                }
            }
            return memtag_operation<Operation>(owner,first,second,third,fourth);
        }
#endif

        // The emitter selects distinct ordinary and tagged fill bridges from
        // the immutable owner. Disabled WasmMTE zeroing uses the ordinary ABI.
        template<bool CheckTags=false>
        static void memtag_fill(::std::uintptr_t owner,::std::uint64_t destination,
            ::std::uint64_t value,::std::uint64_t bytes) noexcept
        {
            auto* memory=actual_memory(owner);
            if(memory==nullptr||stopped())return;
            auto const checked=memory_access(*memory,destination,0u,bytes,[&](::std::span<::std::byte> data) noexcept
                {
                    ::std::size_t at{};
                    while(at<data.size()&&!stopped())
                    {
                        auto const end=at+(::std::min)(data.size()-at,::std::size_t{4096u});
                        auto const bval{static_cast<::std::byte>(value)};
                        if constexpr(::std::atomic_ref<::std::uint64_t>::is_always_lock_free)
                        {
                            constexpr auto word_align{::std::atomic_ref<::std::uint64_t>::required_alignment};
                            auto const word{static_cast<::std::uint64_t>(static_cast<::std::uint8_t>(value)) * UINT64_C(0x0101010101010101)};
                            while(at < end && (reinterpret_cast<::std::uintptr_t>(data.data() + at) & (word_align - 1uz)) != 0uz)
                            { ::std::atomic_ref<::std::byte>(data[at++]).store(bval,::std::memory_order_relaxed); }
                            while(at + 8uz <= end)
                            { ::std::atomic_ref<::std::uint64_t>(*reinterpret_cast<::std::uint64_t*>(data.data() + at)).store(word,::std::memory_order_relaxed); at += 8uz; }
                        }
                        for(;at!=end;++at)::std::atomic_ref<::std::byte>(data[at]).store(bval,::std::memory_order_relaxed);
                    }
                });
            if(!checked)memtag_access_failure(*memory,destination,checked);
        }
        static void memtag_copy(::std::uintptr_t destination_owner,::std::uintptr_t source_owner,
            ::std::uint64_t destination,::std::uint64_t source,::std::uint64_t bytes) noexcept
        {
            auto* dst=actual_memory(destination_owner);auto* src=actual_memory(source_owner);
            if(dst==nullptr||src==nullptr||stopped())return;
            auto copy=[&](::std::span<::std::byte> d,::std::span<::std::byte> s) noexcept
                {
                    // Use canonical Guest offsets for overlap, never differently
                    // tagged native integer pointers into the same owner.
                    auto const da=dst->memtag_shadow.canonical_address(destination);
                    auto const sa=src->memtag_shadow.canonical_address(source);
                    bool const backward=dst==src&&da>sa&&da-sa<bytes;
                    ::std::size_t remaining=d.size();
                    while(remaining!=0u&&!stopped())
                    {
                        auto const count=(::std::min)(remaining,::std::size_t{4096u});
                        auto const offset=backward?remaining-count:d.size()-remaining;
                        if(!backward)
                        {
                            ::std::size_t j{};
                            if constexpr(::std::atomic_ref<::std::uint64_t>::is_always_lock_free)
                            {
                                constexpr auto word_align{::std::atomic_ref<::std::uint64_t>::required_alignment};
                                auto const d_off{reinterpret_cast<::std::uintptr_t>(d.data() + offset) & (word_align - 1uz)};
                                auto const s_off{reinterpret_cast<::std::uintptr_t>(s.data() + offset) & (word_align - 1uz)};
                                if(d_off == s_off && count >= word_align * 2uz)
                                {
                                    while(j < count && (reinterpret_cast<::std::uintptr_t>(d.data() + offset + j) & (word_align - 1uz)) != 0uz)
                                    {
                                        auto const v=::std::atomic_ref<::std::byte>(s[offset + j]).load(::std::memory_order_relaxed);
                                        ::std::atomic_ref<::std::byte>(d[offset + j]).store(v,::std::memory_order_relaxed);
                                        ++j;
                                    }
                                    while(j + 8uz <= count)
                                    {
                                        auto const v=::std::atomic_ref<::std::uint64_t>(*reinterpret_cast<::std::uint64_t*>(s.data() + offset + j)).load(::std::memory_order_relaxed);
                                        ::std::atomic_ref<::std::uint64_t>(*reinterpret_cast<::std::uint64_t*>(d.data() + offset + j)).store(v,::std::memory_order_relaxed);
                                        j += 8uz;
                                    }
                                }
                            }
                            for(;j!=count;++j)
                            {
                                auto const value=::std::atomic_ref<::std::byte>(s[offset + j]).load(::std::memory_order_relaxed);
                                ::std::atomic_ref<::std::byte>(d[offset + j]).store(value,::std::memory_order_relaxed);
                            }
                        }
                        else
                        {
                            for(::std::size_t j{};j!=count;++j)
                            {
                                auto const at=offset+(count-1u-j);
                                auto const value=::std::atomic_ref<::std::byte>(s[at]).load(::std::memory_order_relaxed);
                                ::std::atomic_ref<::std::byte>(d[at]).store(value,::std::memory_order_relaxed);
                            }
                        }
                        remaining-=count;
                    }
                };
            auto const checked=memory_geometry(*dst,[&]<typename D,bool>() noexcept
            {return memory_geometry(*src,[&]<typename S,bool>() noexcept
            {return ::uwvm2::runtime::memtag::with_guest_copy<D,S>(*dst,*src,static_cast<D>(destination),static_cast<S>(source),bytes,copy);});});
            if(!checked)memtag_access_failure(checked.source_failed?*src:*dst,
                checked.source_failed?source:destination,checked.access);
        }
        static void memtag_init(::std::uintptr_t owner,::std::uintptr_t module_owner,
            ::std::uint64_t index,::std::uint64_t destination,::std::uint64_t source,::std::uint64_t bytes) noexcept
        {
            auto* e=active_;auto* memory=actual_memory(owner);
            if(e==nullptr||memory==nullptr||stopped()||!memtag_u32(source)||!memtag_u32(bytes))return;
            if(module_owner!=reinterpret_cast<::std::uintptr_t>(e->child->module_)||
                index>=e->child->module_->local_defined_data_vec_storage.size())
            {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return;}
            auto const payload=::uwvm2::uwvm::runtime::storage::load_wasm_data_segment_payload(
                e->child->module_->local_defined_data_vec_storage.index_unchecked(static_cast<::std::size_t>(index)).data);
            auto const* file=e->child->world_->file(e->child->module_index_);
            if(!file){fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return;}
            auto const base=reinterpret_cast<::std::uintptr_t>(file->source_cbegin());
            auto const begin=reinterpret_cast<::std::uintptr_t>(payload.byte_begin),end=reinterpret_cast<::std::uintptr_t>(payload.byte_end);
            if((begin==0u)!=(end==0u)||(begin&&(begin<base||end<begin||end-base>file->source_size())))
            {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return;}
            auto const size=begin?end-begin:0u;
            if(bytes>size||source>size-bytes)
            {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::memory_out_of_bounds));return;}
            auto const checked=memory_access(*memory,destination,0u,bytes,[&](::std::span<::std::byte> data) noexcept
                {
                    ::std::size_t at{};
                    while(at<data.size()&&!stopped())
                    {
                        auto const end=at+(::std::min)(data.size()-at,::std::size_t{4096u});
                        if constexpr(::std::atomic_ref<::std::uint64_t>::is_always_lock_free)
                        {
                            constexpr auto word_align{::std::atomic_ref<::std::uint64_t>::required_alignment};
                            while(at < end && (reinterpret_cast<::std::uintptr_t>(data.data() + at) & (word_align - 1uz)) != 0uz)
                            {
                                ::std::atomic_ref<::std::byte>(data[at]).store(payload.byte_begin[static_cast<::std::size_t>(source)+at],::std::memory_order_relaxed);
                                ++at;
                            }
                            while(at + 8uz <= end)
                            {
                                ::std::uint64_t w{};
                                ::std::memcpy(&w, payload.byte_begin + static_cast<::std::size_t>(source) + at, 8uz);
                                ::std::atomic_ref<::std::uint64_t>(*reinterpret_cast<::std::uint64_t*>(data.data() + at)).store(w,::std::memory_order_relaxed);
                                at += 8uz;
                            }
                        }
                        for(;at!=end;++at)::std::atomic_ref<::std::byte>(data[at]).store(
                            payload.byte_begin[static_cast<::std::size_t>(source)+at],::std::memory_order_relaxed);
                    }
                });
            if(!checked)memtag_access_failure(*memory,destination,checked);
        }
        template<unsigned Operation>
        [[nodiscard]] static ::std::uint64_t memtag_wait_notify(::std::uintptr_t owner,::std::uint64_t offset,
            ::std::uint64_t pointer,::std::uint64_t expected,::std::int64_t timeout) noexcept
        {
            static_assert(Operation<=2u);
            auto* memory=actual_memory(owner);if(memory==nullptr||stopped())return 0u;
            namespace wt=::uwvm2::runtime::wasm_threads;
            auto const result=[&]() noexcept
            {
                if(memory->memtag_shadow.ignored_bits())return memory_geometry(*memory,[&]<typename Address,bool Shared>() noexcept
                {return ::uwvm2::runtime::memtag::wait_notify<Operation,Address,Shared>(*memory,static_cast<Address>(pointer),offset,expected,timeout);});
                ::uwvm2::runtime::memtag::wait_execution_result r{};
                r.wait=wt::memory_wait_notify64<Operation>(*memory,offset,pointer,expected,timeout);return r;
            }();
            if(!result.access){memtag_access_failure(*memory,pointer,result.access);return 0u;}
            namespace wait=::uwvm2::runtime::wasm_threads;
            switch(result.wait.status)
            {
                case wait::wait_status::notified:case wait::wait_status::not_equal:case wait::wait_status::timed_out:
                    return Operation==0u?result.wait.notified:static_cast<unsigned>(result.wait.status);
                case wait::wait_status::cancelled:
                    if(!active_->lease->cancellation().stop_requested())fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::atomic_wait_cancelled));
                    return 0u; // The mandatory post-call poll prevents Guest result use.
                case wait::wait_status::out_of_bounds:fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::memory_out_of_bounds));break;
                case wait::wait_status::unaligned:fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::unaligned_atomic));break;
                case wait::wait_status::not_shared:fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::atomic_wait_non_shared));break;
                default:fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::atomic_wait_unavailable));break;
            }
            return 0u;
        }
        template<auto Op,bool Tagged>
        static void simd_memory(::std::uintptr_t owner,::std::uint64_t offset,::std::uint64_t pointer,
            ::std::uintptr_t vector_address,::std::uint64_t lane,::std::uintptr_t result_address) noexcept
        {
            namespace emit=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details;
            using code=emit::llvm_jit_simd_code;
            constexpr bool store=Op==code::v128_store||Op==code::v128_store8_lane||
                Op==code::v128_store16_lane||Op==code::v128_store32_lane||Op==code::v128_store64_lane;
            constexpr bool lane_load=Op==code::v128_load8_lane||Op==code::v128_load16_lane||
                Op==code::v128_load32_lane||Op==code::v128_load64_lane;
            constexpr bool lane_store=store&&Op!=code::v128_store;
            constexpr auto width=emit::llvm_jit_simd_details::simd_memory_access_size<Op>();
            auto* memory=actual_memory(owner);if(memory==nullptr||stopped())return;
            if(((store||lane_load)&&vector_address==0u)||(!store&&result_address==0u)||
               ((lane_load||lane_store)&&lane>=16u/width))
            {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return;}
            // Native vector slots are compiler-created static frame allocas,
            // authenticated by the existing final frame/IR witness. Guest
            // operands cannot select either slot address.
            emit::runtime_wasm_v128 value{};
            if constexpr(store||lane_load)value=emit::llvm_jit_simd_read_bridge_value<emit::runtime_wasm_v128>(vector_address);
            auto access=[&](::std::span<::std::byte> data) noexcept
            {
                ::std::array<::std::byte,width> detached{};
                if constexpr(!store)for(::std::size_t i{};i!=width;++i)
                    detached[i]=::std::atomic_ref<::std::byte>(data[i]).load(::std::memory_order_relaxed);
                if constexpr(store)
                {
                    emit::llvm_jit_simd_details::eval_memory_store<Op>(detached.data(),value,static_cast<emit::llvm_jit_simd_details::u8>(lane));
                    for(::std::size_t i{};i!=width;++i)::std::atomic_ref<::std::byte>(data[i]).store(detached[i],::std::memory_order_relaxed);
                }
                else value=emit::llvm_jit_simd_details::eval_memory_load<Op>(detached.data(),value,static_cast<emit::llvm_jit_simd_details::u8>(lane));
            };
            auto const checked{memory_access(*memory,pointer,offset,width,access)};
            if(!checked){memtag_access_failure(*memory,pointer,checked);return;}
            if constexpr(!store)emit::llvm_jit_simd_write_bridge_value(result_address,value);
        }
        template<auto Op>
        static void simd_load(::std::uintptr_t owner,::std::uint32_t offset,::std::int32_t pointer,
            ::std::uintptr_t old_value,::std::uint32_t lane,::std::uintptr_t result) noexcept
        {simd_memory<Op,false>(owner,offset,static_cast<::std::uint32_t>(pointer),old_value,lane,result);}
        template<auto Op>
        static void simd_store(::std::uintptr_t owner,::std::uint32_t offset,::std::int32_t pointer,
            ::std::uintptr_t value,::std::uint32_t lane) noexcept
        {simd_memory<Op,false>(owner,offset,static_cast<::std::uint32_t>(pointer),value,lane,0u);}
        [[nodiscard]] static bool check_memtag_shared_lease_ir(::llvm::Module const& module) noexcept
        {
            namespace emit=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details;
            return emit::validate_memtag_shared_lease_ir(module,sizeof(::std::uintptr_t)*CHAR_BIT,
                emit::get_llvm_jit_host_calling_conv());
        }
        [[nodiscard]] static ::std::uintptr_t memtag_bridge_replacement(::llvm::Function const& declaration,::std::uintptr_t original,
            shared_scalar_shape* shape=nullptr) noexcept
        {
            namespace emit=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details;
            namespace mt=::uwvm2::extension::memtag;
            ::std::uintptr_t replacement{};
            auto geometry=[&]<typename Address,bool Shared>() noexcept
            {
            auto scalar=[&]<unsigned Bits,::std::size_t Bytes,bool Signed,bool Store>() noexcept
            {
                if(original==address(&emit::llvm_jit_memtag_scalar_bridge<Address,Shared,Bits,Bytes,Signed,Store,false>)&&
                   (!Shared||emit::memtag_shared_lease_declaration(declaration,emit::memtag_shared_access_family::scalar,
                       sizeof(::std::uintptr_t)*CHAR_BIT,emit::get_llvm_jit_host_calling_conv())))
                {
                    replacement=address(&memtag_scalar<Bits,Bytes,Signed,Store>);
                    if constexpr(Shared)if(shape)*shape={sizeof(Address)*CHAR_BIT,Bits,Bytes,Signed,Store};
                }
            };
            auto width=[&]<unsigned Bits,::std::size_t Bytes>() noexcept
            {
                scalar.template operator()<Bits,Bytes,false,false>();
                scalar.template operator()<Bits,Bytes,true,false>();
                scalar.template operator()<Bits,Bytes,false,true>();
            };
            width.template operator()<32u,1u>();width.template operator()<32u,2u>();width.template operator()<32u,4u>();
            width.template operator()<64u,1u>();width.template operator()<64u,2u>();width.template operator()<64u,4u>();width.template operator()<64u,8u>();
            if(original==address(&emit::llvm_jit_memtag_atomic_bridge<Address,Shared,false>)&&
               (!Shared||emit::memtag_shared_lease_declaration(declaration,emit::memtag_shared_access_family::atomic,
                   sizeof(::std::uintptr_t)*CHAR_BIT,emit::get_llvm_jit_host_calling_conv())))
                replacement=address(&memtag_atomic);
            auto operation=[&]<mt::opcode Op>() noexcept
            {
                if(original==address(&emit::llvm_jit_memtag_operation_bridge<Op,Address,Shared,false>))
                {
                    if constexpr(Shared && sizeof(Address)==8u &&
                                 (Op==mt::opcode::claim || Op==mt::opcode::claimz || Op==mt::opcode::reserve ||
                                  Op==mt::opcode::activate || Op==mt::opcode::release))
                    {
#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__) && __STDC_HOSTED__
                        if constexpr(Op!=mt::opcode::activate && Op!=mt::opcode::release)
                        {
                            if(mt::software_x86::host_features.bmi2_popcnt)
                            {
                                replacement=address(&memtag_shared64_operation_bmi2<Op>);
                                return;
                            }
                        }
#endif
                        replacement=address(&memtag_shared64_operation<Op>);
                    }
                    else { replacement=address(&memtag_operation<Op>); }
                }
            };
            operation.template operator()<mt::opcode::status>();
            operation.template operator()<mt::opcode::extract>();
            operation.template operator()<mt::opcode::insert>();
            operation.template operator()<mt::opcode::tagbits>();
            operation.template operator()<mt::opcode::startbit>();
            operation.template operator()<mt::opcode::copy>();
            operation.template operator()<mt::opcode::sub>();
            operation.template operator()<mt::opcode::load>();
            operation.template operator()<mt::opcode::untag>();
            operation.template operator()<mt::opcode::untagstore>();
            operation.template operator()<mt::opcode::untagstorez>();
            operation.template operator()<mt::opcode::store>();
            operation.template operator()<mt::opcode::storez>();
            operation.template operator()<mt::opcode::random>();
            operation.template operator()<mt::opcode::randomstore>();
            operation.template operator()<mt::opcode::randomstorez>();
            operation.template operator()<mt::opcode::hint>();
            operation.template operator()<mt::opcode::hintstore>();
            operation.template operator()<mt::opcode::hintstorez>();
            operation.template operator()<mt::opcode::claim>();
            operation.template operator()<mt::opcode::claimz>();
            operation.template operator()<mt::opcode::reserve>();
            operation.template operator()<mt::opcode::activate>();
            operation.template operator()<mt::opcode::release>();

            using code=emit::llvm_jit_simd_code;
            auto simd=[&]<code Op>() noexcept
            {
                constexpr bool store=Op==code::v128_store||Op==code::v128_store8_lane||
                    Op==code::v128_store16_lane||Op==code::v128_store32_lane||Op==code::v128_store64_lane;
                if(original==address(&emit::llvm_jit_memtag_simd_bridge<Op,Address,Shared,false>))
                {
                    replacement=address(&simd_memory<Op,true>);
                    constexpr bool region_simd{
                        Op==code::v128_load || Op==code::v128_store ||
                        Op==code::v128_load8x8_s || Op==code::v128_load8x8_u ||
                        Op==code::v128_load16x4_s || Op==code::v128_load16x4_u ||
                        Op==code::v128_load32x2_s || Op==code::v128_load32x2_u ||
                        Op==code::v128_load8_splat || Op==code::v128_load16_splat ||
                        Op==code::v128_load32_splat || Op==code::v128_load64_splat ||
                        Op==code::v128_load32_zero || Op==code::v128_load64_zero};
                    if constexpr(Shared && region_simd)
                        if(shape)*shape={sizeof(Address)*CHAR_BIT,128u,static_cast<unsigned>(emit::llvm_jit_simd_details::simd_memory_access_size<Op>()),false,store,static_cast<unsigned>(Op)};
                }
                if constexpr(store)
                {
                    if(original==address(&emit::llvm_jit_simd_memory_store_bridge<Op>))replacement=address(&simd_store<Op>);
                    if(original==address(&emit::llvm_jit_memory64_simd_store_bridge<Op>))replacement=address(&simd_store64<Op>);
                }
                else
                {
                    if(original==address(&emit::llvm_jit_simd_memory_load_bridge<Op>))replacement=address(&simd_load<Op>);
                    if(original==address(&emit::llvm_jit_memory64_simd_load_bridge<Op>))replacement=address(&simd_load64<Op>);
                }
            };
            simd.template operator()<code::v128_load>();
            simd.template operator()<code::v128_load8x8_s>();
            simd.template operator()<code::v128_load8x8_u>();
            simd.template operator()<code::v128_load16x4_s>();
            simd.template operator()<code::v128_load16x4_u>();
            simd.template operator()<code::v128_load32x2_s>();
            simd.template operator()<code::v128_load32x2_u>();
            simd.template operator()<code::v128_load8_splat>();
            simd.template operator()<code::v128_load16_splat>();
            simd.template operator()<code::v128_load32_splat>();
            simd.template operator()<code::v128_load64_splat>();
            simd.template operator()<code::v128_store>();
            simd.template operator()<code::v128_load8_lane>();
            simd.template operator()<code::v128_load16_lane>();
            simd.template operator()<code::v128_load32_lane>();
            simd.template operator()<code::v128_load64_lane>();
            simd.template operator()<code::v128_store8_lane>();
            simd.template operator()<code::v128_store16_lane>();
            simd.template operator()<code::v128_store32_lane>();
            simd.template operator()<code::v128_store64_lane>();
            simd.template operator()<code::v128_load32_zero>();
            simd.template operator()<code::v128_load64_zero>();
            if(original==address(&llvm_jit_memtag_trap))replacement=address(&memtag_trap);
            else if(original==address(&emit::llvm_jit_memtag_fill_bridge<Address,Shared,false>))replacement=address(&memtag_fill<true>);
            else if(original==address(&emit::llvm_jit_memtag_copy_bridge<::std::uint32_t,::std::uint32_t,false>))replacement=address(&memtag_copy);
            else if(original==address(&emit::llvm_jit_memtag_init_bridge<Address,Shared,false>))replacement=address(&memtag_init);
            else if(original==address(&emit::llvm_jit_memtag_wait_notify_bridge<0u,Address,Shared,false>))replacement=address(&memtag_wait_notify<0u>);
            else if(original==address(&emit::llvm_jit_memtag_wait_notify_bridge<1u,Address,Shared,false>))replacement=address(&memtag_wait_notify<1u>);
            else if(original==address(&emit::llvm_jit_memtag_wait_notify_bridge<2u,Address,Shared,false>))replacement=address(&memtag_wait_notify<2u>);
            };
            geometry.template operator()<::std::uint32_t,false>();geometry.template operator()<::std::uint32_t,true>();
            geometry.template operator()<::std::uint64_t,false>();geometry.template operator()<::std::uint64_t,true>();
            if(original==address(&emit::llvm_jit_memtag_copy_bridge<::std::uint64_t,::std::uint32_t,false>)||
               original==address(&emit::llvm_jit_memtag_copy_bridge<::std::uint32_t,::std::uint64_t,false>)||
               original==address(&emit::llvm_jit_memtag_copy_bridge<::std::uint64_t,::std::uint64_t,false>))replacement=address(&memtag_copy);
            return replacement;
        }
