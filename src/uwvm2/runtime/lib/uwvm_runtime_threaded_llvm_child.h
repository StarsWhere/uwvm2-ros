// Include INSIDE uwvm2::runtime::lib after the existing cold LLVM materializer
// helpers. The separate *_headers.h belongs at translation-unit scope.
#if defined(UWVM_RUNTIME_LLVM_JIT) && defined(UWVM_UTILS_HAS_FAST_IO_NATIVE_THREAD) && \
    defined(UWVM_CPP_EXCEPTIONS) && !defined(UWVM_TERMINATE_IMME_WHEN_PARSE) && defined(__linux__)
extern "C++"
{
    class ThreadedLlvmChild final
    {
    public:
        enum class run_status:unsigned{completed,group_stopped,rejected};
        enum class preparation_status:unsigned{ok,invalid_world,unsupported_shape,budget,invalid_body,unsupported_bridge,native_failure};
        struct preparation_result
        {::uwvm2::utils::container::std_unique_ptr<ThreadedLlvmChild> child;preparation_status status{preparation_status::invalid_world};};
    private:
        friend class runtime_threaded_profile_bridge;
        struct prepared_object;
        // Only this group's compiler pthread can inspect or replace the object.
        // Its prepaid storage is independent of every guest's execution quota.
        struct object_cache
        {
            ::std::size_t limit{};
            ::uwvm2::utils::container::std_unique_ptr<prepared_object> object;
        };
        using world_type=::uwvm2::uwvm::runtime::initializer::ThreadedChildWorld;
        using module_type=::uwvm2::uwvm::runtime::storage::wasm_module_storage_t;
        using memory_type=::uwvm2::object::memory::linear::native_memory_t;
        using lease_type=::uwvm2::runtime::wasm_threads::ThreadedGroup::ChildLease;
        using local_type=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::local_func_storage_t;
        using target_type=::uwvm2::uwvm::runtime::storage::llvm_jit_raw_call_target_t;
        using native_bridge=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details::threaded_native_bridge;
        struct native_lowering_attempt
        {
            bool allow_shared_scalars{true};
            bool shared_scalars{},polls{},relocated{};
        };
        struct entries { ::uwvm2::utils::container::std_string typed_name,raw_name;::std::uintptr_t typed{},raw{}; };
        struct external { ::uwvm2::utils::container::std_string name;::std::uintptr_t address{}; };
        static constexpr ::std::size_t native_arena_granule{65536u};
        static constexpr ::std::size_t maximum_object_sections{4096u};
        static constexpr ::std::size_t maximum_object_symbols{262144u};
        // Strong world/source precedes every borrowed object and executable.
        world_type::owner world_;
        ::uwvm2::utils::container::std_unique_ptr<::uwvm2::runtime::wasm_threads::code_debug_image> debug_;
        module_type const* module_{};
        ::std::size_t module_index_{};
        ThreadedLlvmChild* graph_{this};
        ::uwvm2::utils::container::std_vector<::uwvm2::utils::container::std_unique_ptr<ThreadedLlvmChild>> peers_{};
        [[nodiscard]] ThreadedLlvmChild* compiled_module(::std::size_t index) noexcept
        { return index==0u ? graph_ : index<=graph_->peers_.size() ? graph_->peers_[index-1u].get() : nullptr; }
        ::std::size_t imports_{},start_{},call_limit_{},code_limit_{};
        ::uwvm2::utils::container::std_vector<local_type> locals_{};
        ::uwvm2::utils::container::std_vector<::uwvm2::uwvm::runtime::storage::gc_object_value> gc_scratch_{};
        ::uwvm2::utils::container::std_vector<entries> entries_{};
        ::uwvm2::utils::container::std_vector<::std::uint_least32_t> local_type_ids_{};
        ::uwvm2::utils::container::std_vector<::uwvm2::utils::container::std_vector<::std::uint_least32_t>> reference_type_ids_{};
        ::uwvm2::utils::container::std_vector<memory_type*> memories_{};
        ::uwvm2::utils::container::std_vector<::uwvm2::utils::container::std_vector<target_type>> table_targets_{};
        ::uwvm2::utils::container::std_vector<::uwvm2::uwvm::runtime::storage::llvm_jit_call_indirect_table_view_t> table_views_{};
        ::std::size_t native_bytes_{},storage_bytes_{},storage_limit_{};
        ::uwvm2::object::memory::linear::threaded_grow_result last_grow_{};
        ::uwvm2::utils::container::std_vector<native_bridge> emitted_bridges_{};
        ::uwvm2::utils::container::std_vector<external> externals_{};
        class native_arena;
        ::uwvm2::utils::container::std_unique_ptr<native_arena> native_arena_{};
        ::uwvm2::runtime::compiler::llvm_jit::fast_io_support::context_owner context_{};
        ::uwvm2::utils::container::delete_owned_ptr<::llvm::ExecutionEngine> engine_{};
        // Listener dies before engine; engine/context die before source/world.
        ::uwvm2::utils::container::std_unique_ptr<details::pending_llvm_jit_code_ranges> ranges_{};
        ::std::atomic_flag running_=ATOMIC_FLAG_INIT;
        bool bound_tables_{},ever_entered_{},reference_dispatch_{};
        // The generated poll only reads this native layout. All fields except
        // the stop byte itself belong exclusively to the active worker.
        struct native_poll_state
        {
            ThreadedLlvmChild* child{};
            ::std::size_t function{SIZE_MAX};
            unsigned char const* stop_byte{};
            unsigned char rejected{};
            bool const* access_checks{};
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
            ThreadedLlvmChild const* authenticated_ros_child{};
            ::std::uintptr_t authenticated_ros_owner{};
#endif
            ::uwvm2::utils::mutex::rwlock_t* scalar_gate{};
        };
        static_assert(::std::is_standard_layout_v<native_poll_state>);
        struct execution final : native_poll_state
        {
            lease_type* const lease;
            ::uwvm2::utils::thread::stop_token const cancellation;
            ::std::size_t depth{};
            bool fp_active{},cross_module{};

            execution(ThreadedLlvmChild& owner,lease_type& worker) noexcept :
                lease{::std::addressof(worker)},cancellation{worker.cancellation()}
            {
                child=::std::addressof(owner);
                stop_byte=cancellation.native_stop_byte();
                access_checks=::std::addressof(::uwvm2::extension::memtag::access_checks_enabled);
            }
        };
        inline static thread_local execution* active_{};
        [[nodiscard]] static native_poll_state const* current_poll_state() noexcept
        {
            // run_entry pins this execution and lease on this native thread
            // until every synchronous native frame (including imports) returns.
            // A missing scope or stop byte always takes the checked host path.
            alignas(::std::atomic_ref<unsigned char>::required_alignment) static unsigned char const always_slow{1u};
            static constexpr native_poll_state unavailable{.stop_byte=&always_slow,.rejected=1u};
            return active_ && active_->stop_byte ? static_cast<native_poll_state const*>(active_) : &unavailable;
        }
        explicit ThreadedLlvmChild(world_type::owner world):world_{::std::move(world)}{}
        ThreadedLlvmChild(ThreadedLlvmChild const&)=delete;
        ThreadedLlvmChild& operator=(ThreadedLlvmChild const&)=delete;
        ThreadedLlvmChild(ThreadedLlvmChild&&)=delete;
        static void fail(::std::uint32_t kind, [[maybe_unused]] bool specified_guest_exception=false) noexcept
        {
            auto* const e=active_;
            if(e==nullptr)return; // Missing scope is rejected by raw entry, never guest success.
            using journal_fault=::uwvm2::runtime::wasm_threads::journal_fault;
            auto const recorded_fault=kind==static_cast<::std::uint32_t>(llvm_jit_trap_kind::unreachable)?journal_fault::unreachable:
                (kind==static_cast<::std::uint32_t>(llvm_jit_trap_kind::memtag_violation) ||
                 kind==static_cast<::std::uint32_t>(llvm_jit_trap_kind::memtag_allocation_rejected))?journal_fault::memtag:journal_fault::execution;
#if defined(UWVM_ROS_ZERO_HOST_DEFAULTS)
            bool specified_guest_trap{specified_guest_exception};
            switch(static_cast<llvm_jit_trap_kind>(kind))
            {
                case llvm_jit_trap_kind::unreachable:
                case llvm_jit_trap_kind::memtag_allocation_rejected:
                case llvm_jit_trap_kind::memtag_violation:
                case llvm_jit_trap_kind::invalid_conversion_to_integer:
                case llvm_jit_trap_kind::integer_divide_by_zero:
                case llvm_jit_trap_kind::integer_overflow:
                case llvm_jit_trap_kind::call_indirect_table_out_of_bounds:
                case llvm_jit_trap_kind::call_indirect_null_element:
                case llvm_jit_trap_kind::call_indirect_type_mismatch:
                case llvm_jit_trap_kind::memory_out_of_bounds:
                case llvm_jit_trap_kind::table_out_of_bounds:
                case llvm_jit_trap_kind::unaligned_atomic:
                case llvm_jit_trap_kind::atomic_wait_non_shared:
                case llvm_jit_trap_kind::null_reference:
                case llvm_jit_trap_kind::array_out_of_bounds:
                case llvm_jit_trap_kind::gc_allocation_failure:
                case llvm_jit_trap_kind::cast_failure: specified_guest_trap=true;break;
                default:break; // Internal/native failures retain their original path.
            }
            {
                namespace crash=::uwvm2::runtime::diagnostic::crash;
                auto category=specified_guest_trap?crash::category::execution:crash::category::internal;
                char const* reason=specified_guest_exception?
                    (kind==static_cast<::std::uint32_t>(eh_failure::resource)?
                        "threaded exception storage capacity exhausted":"uncaught Wasm exception"):
                    "threaded LLVM trap";
                if(static_cast<llvm_jit_trap_kind>(kind)==llvm_jit_trap_kind::unreachable)
                {category=crash::category::unreachable;reason="unreachable";}
                if(static_cast<llvm_jit_trap_kind>(kind)==llvm_jit_trap_kind::memtag_violation)
                {category=crash::category::memtag;reason="memory tag mismatch";}
                if(static_cast<llvm_jit_trap_kind>(kind)==llvm_jit_trap_kind::memtag_allocation_rejected)
                {category=crash::category::memtag;reason="managed memory allocation rejected";}
                if(static_cast<llvm_jit_trap_kind>(kind)==llvm_jit_trap_kind::memory_out_of_bounds)
                {reason="memory access out of bounds";}
                crash::report(category,reason,2u,e->child->module_index_,e->function);
                crash::pause_process();
            }
            if(specified_guest_trap)
            {
                struct fault_transition { execution* actual;::std::uint32_t kind;journal_fault category; } fault{e,kind,recorded_fault};
                if(!::uwvm2::utils::thread::process_exit::run_before_exit_request([](void* pointer) noexcept
                {
                    auto const& current=*static_cast<fault_transition*>(pointer);
                    current.actual->rejected=true;
                    current.actual->lease->request_trap(current.kind,current.actual->child->module_index_,current.actual->function,UINT64_MAX,current.category);
                },::std::addressof(fault)))
                {::uwvm2::utils::thread::process_exit::request_process_exit(0u);}
                return;
            }
#endif
            e->rejected=true;
            e->lease->request_trap(kind,e->child->module_index_,e->function,UINT64_MAX,recorded_fault);
        }
        [[nodiscard]] static bool stopped(execution const& e) noexcept
        {return e.rejected||e.cancellation.stop_requested();}
        [[nodiscard]] static bool stopped() noexcept
        {auto const* e=active_;return e==nullptr||stopped(*e);}
        [[nodiscard]] static ::std::uintptr_t poll(::std::size_t function) noexcept
        {
            if(active_!=nullptr)
            {
                active_->function=function;
                if(!stopped()&&!active_->lease->debug_safepoint(
                    ::uwvm2::runtime::wasm_threads::debug_stop_site::function_boundary,active_->child->module_index_,function)&&!stopped())
                    fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));
            }
            return stopped()?1u:0u;
        }
        // Only compiler-issued, immutable sites in THIS child can become an
        // exact stop. A copied file offset never selects host/native execution.
        static void instruction_point(::std::size_t function,::std::size_t instruction,::std::size_t offset) noexcept
        {
            auto* e=active_;if(e==nullptr||stopped())return;
            // Drain after the previous opcode and before choosing the next
            // journal turn. Hardware ASYNC latches are collected without
            // unwinding across a memory/tag lease or inventing a faulting PC.
            if(::uwvm2::runtime::memtag::deferred::controlled_fault_delivery() &&
               ::uwvm2::extension::memtag::asynchronous_requested() &&
               !::uwvm2::runtime::memtag::deferred::poll(true))return;
            auto* child=e->child;
            if(!child->debug_||!child->debug_->instruction_control_||function<child->imports_||
               function-child->imports_>=child->entries_.size()||!e->lease->owns_current_native_thread()||
               ::std::addressof(e->lease->world())!=child->world_.get())
            {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return;}
            auto const& row=child->debug_->functions_[(function-child->imports_)*2u];
            if(instruction>=row.logical_count||row.logical_begin>child->debug_->logical_.size()||
               row.logical_count>child->debug_->logical_.size()-row.logical_begin)
            {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return;}
            auto const& site=child->debug_->logical_[row.logical_begin+instruction];
            if(site.function!=function||site.instruction!=instruction||offset>UINT64_MAX-row.wasm_begin||
               site.wasm_offset!=row.wasm_begin+offset)
            {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return;}
            e->function=function;
            if(!e->lease->debug_safepoint(::uwvm2::runtime::wasm_threads::debug_stop_site::before_instruction,
                child->module_index_,function,site.wasm_offset,instruction)&&!stopped())
                fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));
        }
        [[nodiscard]] static bool append_instruction_site(void* context,::std::size_t function,
            ::std::size_t offset,::std::size_t& ordinal) noexcept
        {
            auto* child=static_cast<ThreadedLlvmChild*>(context);
            if(!child||!child->debug_||!child->debug_->instruction_control_||function<child->imports_||
               function-child->imports_>=child->entries_.size())return false;
            auto const& body=child->module_->local_defined_function_vec_storage.index_unchecked(function-child->imports_).wasm_code_ptr->body;
            if(offset>=static_cast<::std::size_t>(body.code_end-body.expr_begin))return false;
            auto const& row=child->debug_->functions_[(function-child->imports_)*2u];
            auto& sites=child->debug_->logical_;
            if(row.logical_begin>sites.size())return false;
            if(offset>UINT64_MAX-row.wasm_begin)return false;
            // A lexical end can have two real fallthrough edges. Both physical
            // calls name the SAME source opcode; no second logical PC is minted.
            if(sites.size()>row.logical_begin&&sites.back().function==function&&
               sites.back().wasm_offset==row.wasm_begin+offset)
            {ordinal=sites.size()-row.logical_begin-1u;return true;}
            if(sites.size()==sites.capacity())return false;
            ordinal=sites.size()-row.logical_begin;sites.push_back({function,ordinal,row.wasm_begin+offset});return true;
        }
        [[nodiscard]] static ::std::uintptr_t enter(::std::size_t function) noexcept
        {
            if(active_==nullptr)return 1u;
            active_->function=function;++active_->depth;
            if(active_->depth>active_->child->call_limit_)
                fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));
            // Existing typed control hook; no exact instruction/native PC or
            // source-line claim is manufactured from optimized LLVM blocks.
            return poll(function);
        }
        // The cold compiler selects these targets for cancellation-only
        // boundary polls. Entry also accounts for the native call depth.
        [[nodiscard]] static ::std::uintptr_t cancellation_poll(::std::size_t function) noexcept
        {if(active_!=nullptr)active_->function=function;return stopped()?1u:0u;}
        [[nodiscard]] static ::std::uintptr_t cancellation_enter(::std::size_t function) noexcept
        {
            if(active_==nullptr)return 1u;
            active_->function=function;++active_->depth;
            if(active_->depth>active_->child->call_limit_)
                fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));
            return cancellation_poll(function);
        }
        static void leave() noexcept
        {if(active_==nullptr)return;if(active_->depth==0u)fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));else --active_->depth;}
        static void trap(::std::uint32_t kind,::std::uintptr_t,::std::uintptr_t) noexcept{fail(kind);}
        static void memory_trap(::std::size_t,::std::uint64_t,::std::uint64_t,::std::uint32_t,
            ::std::uint64_t,::std::size_t,::std::uintptr_t,::std::uintptr_t) noexcept
        {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::memory_out_of_bounds));}
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
        // run_entry installs this stack execution only in the authenticated
        // worker's TLS. Its lease and the private module graph live through
        // return. A different active child must authenticate its own identity.
        [[nodiscard,gnu::noinline]] static bool check_ros_owner(execution& e,::std::uintptr_t owner) noexcept
        {
            if(e.child==nullptr||e.lease==nullptr)return false;
            auto const& child{*e.child};
            if(owner != (child.module_index_+1u)*2u ||
               !e.lease->owns_current_native_thread() ||
               ::std::addressof(e.lease->world()) != child.world_.get() ||
               child.module_index_ >= child.world_->module_count() ||
               ::std::addressof(e.lease->admission()) != ::std::addressof(child.world_->admission()))
            {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return false;}
            e.authenticated_ros_child = e.child;
            e.authenticated_ros_owner = owner;
            return true;
        }
        [[nodiscard]] static bool valid_ros_provenance(execution& e,::std::uintptr_t token) noexcept
        {
            auto const owner=token & ~::std::uintptr_t{1u};
            // The worker lease is immutable. The module pointer can change at
            // an import or reference call, so match BOTH parts of the last
            // authenticated identity on every use. Zero is never a valid owner.
            if(owner!=0u && owner==e.authenticated_ros_owner && e.child==e.authenticated_ros_child)return true;
            return check_ros_owner(e,owner);
        }
        [[nodiscard]] static bool accepts_ros_provenance(::std::uintptr_t token) noexcept
        {
            auto* const e=active_;
            return e!=nullptr&&valid_ros_provenance(*e,token)&&!stopped(*e);
        }
        [[nodiscard]] static ::std::uintptr_t seed_ros_provenance(::std::uintptr_t own_module) noexcept
        {return accepts_ros_provenance(own_module)?((active_->child->module_index_+1u)*2u | static_cast<::std::uintptr_t>(active_->cross_module)):0u;}
        static void publish_ros_provenance(::std::uintptr_t token) noexcept
        {(void)accepts_ros_provenance(token);}
        [[nodiscard]] static ::std::uintptr_t ros_cancellation_poll(::std::size_t function,::std::uintptr_t token) noexcept
        {
            auto* const e=active_;
            if(e==nullptr)return 1u;
            bool const valid=valid_ros_provenance(*e,token);
            // Preserve the prior fault location if authentication rejects the
            // token, then publish this boundary and observe live cancellation.
            e->function=function;
            return !valid||stopped(*e);
        }
        template<auto Control>
        [[nodiscard]] static ::std::uintptr_t ros_control_probe(::std::size_t function,::std::uintptr_t token) noexcept
        {
            publish_ros_provenance(token);
            return Control(function);
        }
        static void ros_control_leave(::std::uintptr_t token) noexcept
        {
            publish_ros_provenance(token);
            leave();
        }
#endif
        [[nodiscard]] static memory_type* actual_memory(::std::uintptr_t address) noexcept
        {
            if(active_==nullptr)return nullptr;
            for(auto* memory:active_->child->memories_)
                if(reinterpret_cast<::std::uintptr_t>(memory)==address)return memory;
            fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return nullptr;
        }
        // Exact original raw import ABI, but resolution is the real lease/world
        // dispatcher. No g_runtime, g_import_call_cache or parent native entry.
        static void import_call(::std::uintptr_t module,::std::size_t function,
            ::std::uintptr_t result,::std::size_t result_bytes,::std::uintptr_t params,::std::size_t param_bytes) noexcept
        {
            auto* e=active_;if(e==nullptr||stopped())return;
            if(module!=reinterpret_cast<::std::uintptr_t>(e->child->module_)||function>=e->child->imports_||
               (result_bytes!=0u&&result==0u)||(param_bytes!=0u&&params==0u))
            {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return;}
            ::std::size_t target_module{},target_function{};
            if(e->child->world_->resolve_wasm_import(e->child->module_index_,function,target_module,target_function))
            {
                auto* callee=e->child->compiled_module(target_module);
                if(!callee || target_function<callee->imports_ || target_function-callee->imports_>=callee->entries_.size())
                {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return;}
                auto const* type=callee->module_->local_defined_function_vec_storage.index_unchecked(target_function-callee->imports_).function_type_ptr;
                auto const layout=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details::get_runtime_wasm_call_abi_layout(*type);
                if(!layout.valid || layout.parameter_bytes!=param_bytes || layout.result_bytes!=result_bytes)
                {fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return;}
                auto* const caller=e->child;auto const previous_function=e->function;auto const previous_crossing=e->cross_module;
                ::uwvm2::extension::memtag::scoped_access_checks tag_checks{callee->module_->effective_module_checks_tags()};
                e->child=callee;e->cross_module=previous_crossing || caller!=callee;
                using entry=void(UWVM2_RUNTIME_LLVM_JIT_RAW_ENTRY_PTR_ABI*)(::std::uintptr_t,::std::uintptr_t,::std::size_t,::std::uintptr_t,::std::size_t);
                auto raw=reinterpret_cast<entry>(callee->entries_[target_function-callee->imports_].raw);
                if(!raw)fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));
                else raw(0u,result,result_bytes,params,param_bytes);
                e->child=caller;e->function=previous_function;e->cross_module=previous_crossing;
                return;
            }
            details::scoped_llvm_wasm_host_fp_environment_restore host_fp{e->fp_active};
            if(!host_fp.ready()){fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return;}
            auto const status=::uwvm2::runtime::wasm_threads::dispatch_import(*e->lease,*e->child->world_,e->child->module_index_,e->function,function,
                {reinterpret_cast<::std::byte*>(result),result_bytes},{reinterpret_cast<::std::byte const*>(params),param_bytes},e->cross_module);
            using status_type=::uwvm2::runtime::wasm_threads::host_dispatch_status;
            if(status==status_type::rejected)fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));
            else if(status==status_type::group_stopped&&!e->lease->cancellation().stop_requested())
                fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));
        }
        [[nodiscard]] static bool memory64(memory_type const& memory) noexcept
        { return memory.status==decltype(memory.status)::wasm64; }
        template<typename Function>
        [[nodiscard]] static auto memory_geometry(memory_type const& memory,Function&& function) noexcept
        {
            bool const shared=::uwvm2::runtime::wasm_threads::is_shared(memory);
            if(memory64(memory))return shared?function.template operator()<::std::uint64_t,true>():function.template operator()<::std::uint64_t,false>();
            return shared?function.template operator()<::std::uint32_t,true>():function.template operator()<::std::uint32_t,false>();
        }
        // Geometry comes from an authenticated native owner, never a journal or
        // guest integer. Both full-width arithmetic and the complete span are
        // checked while its allocation is pinned, before the callback can write.
        template<typename Function>
        [[nodiscard]] static auto memory_access(memory_type const& memory,::std::uint64_t pointer,
            ::std::uint64_t offset,::std::uint64_t bytes,Function&& function) noexcept
        {
            using result=::uwvm2::extension::memtag::access_result;
            if(!memory64(memory)&&pointer>UINT32_MAX)
                return result{.error=::uwvm2::extension::memtag::access_error::out_of_bounds};
            if(memory.memtag_shadow.ignored_bits())return memory_geometry(memory,[&]<typename Address,bool Shared>() noexcept
            {return ::uwvm2::runtime::memtag::with_guest_access<Address,Shared>(memory,static_cast<Address>(pointer),offset,bytes,function);});
            return ::uwvm2::runtime::memtag::details::with_snapshot(memory,[&](::std::span<::std::byte> data) noexcept
            {
                if(offset>data.size()||pointer>data.size()-offset||bytes>data.size()-offset-pointer)
                    return result{.error=::uwvm2::extension::memtag::access_error::out_of_bounds};
                function(data.subspan(static_cast<::std::size_t>(pointer+offset),static_cast<::std::size_t>(bytes)));
                return result{};
            });
        }
        template<unsigned Operation>
        [[nodiscard]] static ::std::uint32_t wait_notify(::std::uintptr_t owner,::std::uint32_t offset,
            ::std::uint32_t pointer,::std::uint64_t expected,::std::int64_t timeout) noexcept
        {return static_cast<::std::uint32_t>(memtag_wait_notify<Operation>(owner,offset,pointer,expected,timeout));}
        template<unsigned Operation>
        [[nodiscard]] static ::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details::llvm_jit_atomic_address_carrier_t
            wait_notify64(::std::uintptr_t owner,::std::uint64_t offset,::std::uint64_t pointer,
                ::std::uint64_t expected,::std::int64_t timeout) noexcept
        {return static_cast<::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details::llvm_jit_atomic_address_carrier_t>(
            memtag_wait_notify<Operation>(owner,offset,pointer,expected,timeout));}
        [[nodiscard]] static ::std::uint64_t grow_unrecorded(memory_type* memory,::std::size_t original_maximum,::std::uint64_t delta) noexcept
        {
            namespace linear=::uwvm2::object::memory::linear;using phase=linear::threaded_grow_status;
            if(active_==nullptr||memory==nullptr||stopped())return UINT64_MAX;
            auto* e=active_;
            auto record_failure=[&](phase why,bool tainted) noexcept
            {e->rejected=true;e->lease->report_memory_failure(static_cast<::std::uint32_t>(why),tainted,e->child->module_index_,e->function,UINT64_MAX);};
            if(!e->lease->full_source_reset_required()){record_failure(phase::invalid,false);return UINT64_MAX;}
            auto const cap=e->child->world_->memory_growth_limit(*memory,original_maximum);
            if(delta>SIZE_MAX||!e->child->world_->charge_memory_growth(*memory,delta,cap))return UINT64_MAX;
            auto const result=memory->grow_threaded_profile(static_cast<::std::size_t>(delta),cap,e->lease->cancellation());
            e->child->last_grow_=result;
            switch(result.status)
            {
                case phase::success:return result.old_pages;
                case phase::limit:case phase::commit_failed:return UINT64_MAX;
                case phase::cancelled:
                    if(!e->lease->cancellation().stop_requested())record_failure(phase::invalid,false);
                    return UINT64_MAX;
                case phase::rollback_failed:record_failure(result.status,true);return UINT64_MAX;
                case phase::invalid:record_failure(result.status,result.tainted);return UINT64_MAX;
            }
            record_failure(phase::invalid,false);return UINT64_MAX;
        }
        [[nodiscard]] static ::std::uint64_t grow_actual(memory_type* memory,::std::size_t original_maximum,::std::uint64_t delta) noexcept
        {
            if(active_==nullptr||memory==nullptr||stopped())return UINT64_MAX;
            auto const cap=active_->child->world_->memory_growth_limit(*memory,original_maximum);
            return ::uwvm2::runtime::wasm_threads::journal_memory_grow(delta,memory->get_page_size(),cap,
                [&]() noexcept{return grow_unrecorded(memory,original_maximum,delta);});
        }
        [[nodiscard]] static ::std::int32_t memory_grow(::std::uintptr_t owner,::std::size_t maximum,::std::int32_t delta) noexcept
        {return ::std::bit_cast<::std::int32_t>(static_cast<::std::uint32_t>(grow_actual(actual_memory(owner),maximum,static_cast<::std::uint32_t>(delta))));}
        [[nodiscard]] static ::std::int64_t memory_grow64(::std::uintptr_t owner,::std::size_t maximum,::std::int64_t delta) noexcept
        {return ::std::bit_cast<::std::int64_t>(grow_actual(actual_memory(owner),maximum,static_cast<::std::uint64_t>(delta)));}
        [[nodiscard]] static ::std::int32_t memory_size(::std::uintptr_t owner) noexcept
        {auto* memory=actual_memory(owner);return memory&&!stopped()?static_cast<::std::int32_t>(memory->get_page_size()):0;}
        [[nodiscard]] static ::std::int64_t memory_size64(::std::uintptr_t owner) noexcept
        {auto* memory=actual_memory(owner);return memory&&!stopped()?static_cast<::std::int64_t>(memory->get_page_size()):0;}
#include "uwvm_runtime_threaded_llvm_exception.h"
#include "uwvm_runtime_threaded_llvm_shared_scalar_ir.h"
#include "uwvm_runtime_threaded_llvm_memtag.h"
#include "uwvm_runtime_threaded_llvm_linear_memory.h"
#include "uwvm_runtime_threaded_llvm_control.h"
#include "uwvm_runtime_threaded_llvm_shared_scalar.h"
#include "uwvm_runtime_threaded_llvm_scalar_region.h"
#include "uwvm_runtime_threaded_llvm_memory.h"
#include "uwvm_runtime_threaded_llvm_stack.h"
#include "uwvm_runtime_threaded_llvm_factory.h"
        [[nodiscard]] static preparation_result prepare_graph(world_type::owner const& world,
            ::uwvm2::runtime::wasm_threads::ThreadedGroup::CompilerLease const& compiler,
            ::std::size_t backend_storage_budget, ::uwvm2::runtime::wasm_threads::threaded_llvm_limits const& llvm_limits,
            native_lowering_attempt* lowering,object_cache* cache=nullptr) noexcept
        {
            if(!world)return {{},preparation_status::invalid_world};
            auto const& limits=world->admission().limits();
            if(!llvm_limits.valid(limits.max_child_code_bytes))return {{},preparation_status::invalid_world};
            auto result=build(world,compiler,backend_storage_budget,limits.max_child_code_bytes,0u,llvm_limits,lowering,cache);
            if(!result.child)return result;
            auto& root=*result.child;
            bool const diagnose=!lowering || !lowering->relocated || ::uwvm2::uwvm::io::show_verbose;
            try
            {
                root.peers_.reserve(world->module_count()-1u);
                ::std::size_t storage=root.storage_bytes_,code=root.native_bytes_;
                for(::std::size_t m{1u};m<world->module_count();++m)
                {
                    if(storage>=backend_storage_budget)return {{},preparation_status::budget};
                    auto next=build(world,compiler,backend_storage_budget-storage,limits.max_child_code_bytes-code,m,llvm_limits,lowering);
                    if(!next.child)return next;
                    auto& peer=*next.child;
                    if(peer.native_bytes_>limits.max_child_code_bytes-code || peer.storage_bytes_>backend_storage_budget-storage)
                    {
                        if(diagnose)::fast_io::perrln("uwvm: [error] WASI Threads LLVM module ",m," requires ",peer.native_bytes_,
                            " code bytes and ",peer.storage_bytes_," storage bytes, remaining ",limits.max_child_code_bytes-code,
                            " code bytes and ",backend_storage_budget-storage," storage bytes");
                        return {{},preparation_status::budget};
                    }
                    storage+=peer.storage_bytes_;code+=peer.native_bytes_;peer.graph_=&root;
                    root.maximum_fixed_frame_=(::std::max)(root.maximum_fixed_frame_,peer.maximum_fixed_frame_);
                    root.peers_.push_back(::std::move(next.child));
                }
                if(!root.peers_.empty())
                {
                    // Cross-module recursion shares ONE call depth and native
                    // stack. A per-object acyclic graph cannot lower this bound.
                    auto const frame=root.maximum_fixed_frame_+native_call_push;
                    if(frame>SIZE_MAX/(root.call_limit_+1u))return {{},preparation_status::budget};
                    root.guest_fixed_stack_charge_=frame*(root.call_limit_+1u);
                    if(root.guest_fixed_stack_charge_>root.guest_native_stack_usable_bytes_)
                    {
                        if(diagnose)root.report_native_stack_budget("module graph");
                        return {{},preparation_status::budget};
                    }
                    auto const registry=root.peers_.capacity()*sizeof(::uwvm2::utils::container::std_unique_ptr<ThreadedLlvmChild>);
                    if(registry>backend_storage_budget-storage)return {{},preparation_status::budget};
                    storage+=registry;
                    if(root.debug_)
                    {
                        auto const before=root.debug_->allocated_bytes();
                        for(auto const& peer:root.peers_)
                        {
                            if(!peer->debug_)return {{},preparation_status::invalid_world};
                            auto const base=root.debug_->logical_.size();
                            for(auto row:peer->debug_->functions_)
                            {
                                if(row.logical_begin>SIZE_MAX-base)return {{},preparation_status::budget};
                                row.logical_begin+=base;root.debug_->functions_.push_back(row);
                            }
                            root.debug_->logical_.insert(root.debug_->logical_.end(),peer->debug_->logical_.begin(),peer->debug_->logical_.end());
                            root.debug_->cfi_.insert(root.debug_->cfi_.end(),peer->debug_->cfi_.begin(),peer->debug_->cfi_.end());
                        }
                        auto const after=root.debug_->allocated_bytes();
                        if(after<before)return {{},preparation_status::invalid_world};
                        if(after-before>backend_storage_budget-storage)return {{},preparation_status::budget};
                        storage+=after-before;
                    }
                }
                root.storage_bytes_=storage;root.native_bytes_=code;
                return result;
            }
            catch(::std::bad_alloc const&){return {{},preparation_status::budget};}
        }
    public:
        // Only the group-owned compiler worker prepares this unpublished graph.
        [[nodiscard]] static preparation_result prepare(world_type::owner world,
            ::uwvm2::runtime::wasm_threads::ThreadedGroup::CompilerLease const& compiler,
            ::std::size_t backend_storage_budget,::uwvm2::runtime::wasm_threads::threaded_llvm_limits const& llvm_limits,
            object_cache* cache=nullptr) noexcept
        {
            native_lowering_attempt lowering{};
            auto result=prepare_graph(world,compiler,backend_storage_budget,llvm_limits,&lowering,cache);
            if(!result.child && lowering.relocated && !compiler.cancellation().stop_requested())
            {
                // Symbol counts, native frames and relocation charges can differ.
                // Requalify the original absolute-address emission under the same limits.
                if(::uwvm2::uwvm::io::show_verbose)
                    ::fast_io::perrln("uwvm: [verbose] WASI Threads LLVM group object fallback status=",static_cast<unsigned>(result.status));
                lowering={};
                result=prepare_graph(world,compiler,backend_storage_budget,llvm_limits,&lowering);
            }
            auto retryable=[&]() noexcept
            {
                return (result.status==preparation_status::budget||result.status==preparation_status::native_failure||
                        result.status==preparation_status::unsupported_bridge)&&!compiler.cancellation().stop_requested();
            };
            // An optional transformation can exceed the combined graph's code,
            // frame or binding budget. Requalify the original scalar calls with
            // native polls first. Each unpublished graph uses the same limits
            // and repeats the complete owner, bridge, stack and cycle proofs.
            if(lowering.shared_scalars&&retryable())
            {
                lowering={.allow_shared_scalars=false};
                result=prepare_graph(world,compiler,backend_storage_budget,llvm_limits,&lowering);
            }
            if(lowering.polls&&retryable())return prepare_graph(world,compiler,backend_storage_budget,llvm_limits,nullptr);
            return result;
        }
        // Cold actual-active-segment rebind. No compiler/type-walk/allocation,
        // no ordinary compact-view update and no second engine. Root owns the
        // genuine unlaunched reservation, marks shared effects BEFORE active
        // writes and calls this before handing this backend to native launch.
        [[nodiscard]] bool refresh_table_views_before_launch() noexcept
        {
            if(running_.test_and_set())return false;
            struct release_flag{::std::atomic_flag& flag;~release_flag(){flag.clear();}} release{running_};
            if(ever_entered_||!world_||!world_->admission().owns_actual_generation())return false;
            auto code=world_->validated_code();
            if(!code||!code->covers(*world_))return false;
            // A failed fixed-shape validation never leaves callable half-views.
            // Root must full-reset after actual shared active effects, even
            // when native launch has not happened yet.
            if(!validate_table_targets_noalloc())
            {for(auto& view:table_views_)view={};bound_tables_=false;return false;}
            for(auto& peer:peers_)if(!peer->refresh_table_targets_noalloc())return false;
            return refresh_table_targets_noalloc();
        }
        [[nodiscard]] auto const& retained_world() const noexcept{return world_;}
        [[nodiscard]] auto debug_image() const noexcept{return debug_.get();}
        [[nodiscard]] ::std::size_t owned_code_bytes() const noexcept{return native_bytes_;}
        [[nodiscard]] ::std::size_t owned_storage_bytes() const noexcept{return storage_bytes_;}
        // Fixed actual-code frame records only. This is not a Native Host/
        // compiler stack certificate and cannot authorize profile publication.
        [[nodiscard]] auto actual_fixed_frame_records() const noexcept
        {return ::std::span<native_frame_record const>{native_frames_};}
        [[nodiscard]] ::std::size_t actual_fixed_guest_stack_charge() const noexcept{return guest_fixed_stack_charge_;}

        [[nodiscard]] ::std::size_t compiled_guest_stack_usable_bytes() const noexcept{return guest_native_stack_usable_bytes_;}
        [[nodiscard]] ::std::size_t compiler_worker_stack_usable_bytes() const noexcept{return compiler_native_stack_usable_bytes_;}

        // Host reads only after actual worker retirement, never concurrently.
        [[nodiscard]] auto const& last_grow_observation() const noexcept{return last_grow_;}
        [[nodiscard]] run_status run_entry(lease_type& lease,::std::size_t function,
            ::std::span<::std::byte> results,::std::span<::std::byte const> params,::std::size_t selected_module=SIZE_MAX) noexcept
        {
            if(selected_module!=SIZE_MAX && selected_module!=module_index_)
            {auto* selected=compiled_module(selected_module);return selected?selected->run_entry(lease,function,results,params):run_status::rejected;}
            if(function<imports_)
            {
                ::std::size_t target_module{},target_function{};
                if(!world_||!world_->resolve_wasm_import(module_index_,function,target_module,target_function))return run_status::rejected;
                auto* selected=compiled_module(target_module);
                return selected?selected->run_entry(lease,target_function,results,params):run_status::rejected;
            }
            if(!world_||::std::addressof(lease.world())!=world_.get()||!lease.owns_current_native_thread()||
               ::std::addressof(lease.admission())!=::std::addressof(world_->admission())||active_!=nullptr||
               lease.native_stack_usable_bytes()!=guest_native_stack_usable_bytes_||
               function<imports_||function-imports_>=entries_.size()||entries_[function-imports_].raw==0u)
                return run_status::rejected;
            auto const& declaration=module_->local_defined_function_vec_storage.index_unchecked(function-imports_);
            if(declaration.function_type_ptr==nullptr)return run_status::rejected;
            auto const layout=::uwvm2::runtime::compiler::llvm_jit::compile_all_from_uwvm::details::get_runtime_wasm_call_abi_layout(*declaration.function_type_ptr);
            if(!layout.valid||layout.parameter_bytes!=params.size()||layout.result_bytes!=results.size()||running_.test_and_set())
                return run_status::rejected;
            struct reset_flag{::std::atomic_flag& value;~reset_flag(){value.clear();}} reset{running_};
            if(!bound_tables_)return run_status::rejected;
            if(!::uwvm2::runtime::memtag::prepare_hardware_thread()) { return run_status::rejected; }
            ::uwvm2::runtime::memtag::deferred::entry_scope memtag_delivery{};
            if(!memtag_delivery.enter()) { return run_status::rejected; }
            ever_entered_=true;
            execution e{*this,lease};
            if(e.cancellation.stop_requested())return run_status::group_stopped;
            ::uwvm2::extension::memtag::scoped_access_checks tag_checks{module_->effective_module_checks_tags()};
            active_=::std::addressof(e);
            struct reset_active{~reset_active(){leave_scalar_region();active_=nullptr;}} reset_scope;
            ::uwvm2::runtime::wasm_threads::execution_scope waits{lease.waits(),e.cancellation,lease.debug_wait_attachment()};
            details::scoped_llvm_wasm_fp_environment guest_fp{e.fp_active};
            if(!guest_fp.ready()){fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return run_status::rejected;}
            using entry=void(UWVM2_RUNTIME_LLVM_JIT_RAW_ENTRY_PTR_ABI*)(::std::uintptr_t,::std::uintptr_t,::std::size_t,::std::uintptr_t,::std::size_t);
            auto actual=reinterpret_cast<entry>(entries_[function-imports_].raw);
            actual(0u,reinterpret_cast<::std::uintptr_t>(results.data()),results.size(),
                reinterpret_cast<::std::uintptr_t>(params.data()),params.size());
            memtag_delivery.finish();
            if(e.depth!=0u){fail(static_cast<::std::uint32_t>(llvm_jit_trap_kind::runtime_invariant_failure));return run_status::rejected;}
            if(!e.rejected&&!e.cancellation.stop_requested()&&eh_pending_!=0u)
            {exception_failure(eh_failure::uncaught);return run_status::rejected;}
            if(e.rejected)return run_status::rejected;
            return e.cancellation.stop_requested()?run_status::group_stopped:run_status::completed;
        }
        [[nodiscard]] run_status run(lease_type& lease,::std::uint32_t tid,::std::uint32_t argument) noexcept
        {
            if(tid==0u||tid>=(1u<<29u))return run_status::rejected;
            // Native-endian raw ABI, not guest offsets; libc owns stack/TLS setup.
            ::std::array<::std::uint32_t,2u> params{tid,argument};
            return run_entry(lease,start_,{},::std::as_bytes(::std::span{params}));
        }
        ~ThreadedLlvmChild()
        {
            // Root group owns this object until real pthread join. A live entry
            // cannot be detached, handed off, reset or destroyed as "retired".
            if(running_.test())::fast_io::fast_terminate();
            // Views are this engine's private allocation, never parent module
            // arrays. Detach before target vectors / engine / world destruction.
            for(auto& view:table_views_)view={};
        }
    };
    inline ::std::uintptr_t threaded_exception_bridge_api::pending() noexcept{return ThreadedLlvmChild::exception_pending();}
    inline void threaded_exception_bridge_api::publish(::std::uintptr_t module,::std::uintptr_t tag,::std::uintptr_t tuple,::std::size_t bytes) noexcept
    {ThreadedLlvmChild::exception_publish(module,tag,tuple,bytes);}
    inline ::std::uintptr_t threaded_exception_bridge_api::matches(::std::uintptr_t token,::std::uintptr_t tag) noexcept
    {return ThreadedLlvmChild::exception_matches(token,tag);}
    inline void threaded_exception_bridge_api::copy(::std::uintptr_t token,::std::uintptr_t tag,::std::uintptr_t output,::std::size_t bytes) noexcept
    {ThreadedLlvmChild::exception_copy(token,tag,output,bytes);}
    inline void threaded_exception_bridge_api::make_reference(::std::uintptr_t token,::std::uintptr_t output) noexcept
    {ThreadedLlvmChild::exception_make_reference(token,output);}
    inline void threaded_exception_bridge_api::consume(::std::uintptr_t token) noexcept{ThreadedLlvmChild::exception_consume(token);}
    inline void threaded_exception_bridge_api::throw_reference(::std::uintptr_t module,::std::uintptr_t input) noexcept
    {ThreadedLlvmChild::exception_throw_reference(module,input);}
}
#endif
