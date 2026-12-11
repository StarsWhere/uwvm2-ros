// Preserve native ELF macros while using LLVM enumerators in this member fragment.
#pragma push_macro("SHT_RELA")
#pragma push_macro("R_X86_64_64")
#pragma push_macro("SHT_REL")
#pragma push_macro("R_386_32")
#pragma push_macro("R_AARCH64_ABS64")
#pragma push_macro("R_ARM_ABS32")
#undef SHT_RELA
#undef R_X86_64_64
#undef SHT_REL
#undef R_386_32
#undef R_AARCH64_ABS64
#undef R_ARM_ABS32
// PRIVATE actual generated-object fixed-frame evidence. SOURCE ONLY.
// This does NOT certify libLLVM compiler-worker or Native import call chains.
        // Object witnesses use the native target ABI, never a guest-selected
        // machine, relocation kind or presumed pointer width.
#if defined(__x86_64__) && __SIZEOF_POINTER__ == 8
        static constexpr auto native_object_arch=::llvm::Triple::x86_64;
        static constexpr unsigned native_stack_relocation=::llvm::ELF::R_X86_64_64;
        static constexpr ::std::size_t native_call_push=8u;
        static constexpr bool native_stack_rela=true;
        static constexpr ::std::string_view native_printer="X86 Assembly Printer";
#elif defined(__i386__) && __SIZEOF_POINTER__ == 4
        static constexpr auto native_object_arch=::llvm::Triple::x86;
        static constexpr unsigned native_stack_relocation=::llvm::ELF::R_386_32;
        static constexpr ::std::size_t native_call_push=4u;
        static constexpr bool native_stack_rela=false;
        static constexpr ::std::string_view native_printer="X86 Assembly Printer";
#elif defined(__aarch64__) && __SIZEOF_POINTER__ == 8
        static constexpr auto native_object_arch=::llvm::Triple::aarch64;
        static constexpr unsigned native_stack_relocation=::llvm::ELF::R_AARCH64_ABS64;
        static constexpr ::std::size_t native_call_push=0u; // BL writes LR; its saved slot is in MFI.
        static constexpr bool native_stack_rela=true;
        static constexpr ::std::string_view native_printer="AArch64 Assembly Printer";
#elif defined(__arm__) && __SIZEOF_POINTER__ == 4
        static constexpr auto native_object_arch=::llvm::Triple::arm;
        static constexpr unsigned native_stack_relocation=::llvm::ELF::R_ARM_ABS32;
        static constexpr ::std::size_t native_call_push=0u; // BL writes LR, for AAPCS soft and hard float.
        static constexpr bool native_stack_rela=false;
        static constexpr ::std::string_view native_printer="ARM Assembly Printer";
#else
        static constexpr auto native_object_arch=::llvm::Triple::UnknownArch;
        static constexpr unsigned native_stack_relocation=0u;
        static constexpr ::std::size_t native_call_push=0u;
        static constexpr bool native_stack_rela=false;
        static constexpr ::std::string_view native_printer{};
#endif
        // AArch64 rebinds the cached object through LLVM RuntimeDyld for each
        // worker. Only x86-64 has a separately verified loaded-image plan.
        static constexpr bool supports_group_object_cache =
            native_object_arch == ::llvm::Triple::x86_64 || native_object_arch == ::llvm::Triple::aarch64;
        static constexpr unsigned native_address_bytes=sizeof(void*);
#if defined(__linux__) && ((defined(__x86_64__) && __SIZEOF_POINTER__ == 8) || (defined(__i386__) && __SIZEOF_POINTER__ == 4))
        // The SysV x86 backends realign fixed AVX and AVX-512 spill slots in the prologue.
        static constexpr bool native_sysv_wide_vector_spills=true;
#else
        static constexpr bool native_sysv_wide_vector_spills=false;
#endif
#if defined(__arm__) && __SIZEOF_POINTER__ == 4
        // AAPCS stack alignment is eight; fixed v128 spills require sixteen.
        // The target's one downward alignment can consume at most 15 bytes.
        static constexpr bool native_fixed_v128_realign=true;
#else
        static constexpr bool native_fixed_v128_realign=false;
#endif
#if defined(__linux__) && defined(__arm__) && !defined(__ARM_DWARF_EH__) && defined(__GLIBC__) && \
    defined(UWVM2_ENABLE_LINUX_ARM_EHABI_PRODUCT) && UWVM2_ENABLE_LINUX_ARM_EHABI_PRODUCT == 1 && \
    defined(LLVM_UWVM_ARM_TAILCC_UNWIND_FIXED) && LLVM_UWVM_ARM_TAILCC_UNWIND_FIXED == 1
        static constexpr bool native_arm_bounded_call_frame=true;
#else
        static constexpr bool native_arm_bounded_call_frame=false;
#endif
        struct native_frame_record
        {
            ::uwvm2::utils::container::std_string name;
            ::std::uint64_t section{UINT64_MAX},offset{UINT64_MAX},bytes{},object_bytes{UINT64_MAX},transient_bytes{};
        };
        struct native_call_edge {::std::size_t caller{},callee{};};
        struct acyclic_bound {bool valid{},acyclic{};::std::size_t bytes{};};
        // Pure cold proof over exact object/MFI frame costs. Acyclic call chains
        // cannot repeat their largest frame at every configured recursion depth.
        // Unknown indirect targets and recursive graphs retain the original
        // depth envelope; this never relaxes the final machine/object witness.
        [[nodiscard]] static acyclic_bound prove_acyclic_stack(
            ::std::span<::std::size_t const> costs,::std::span<native_call_edge const> edges)
        {
            if(costs.empty()||costs.size()==SIZE_MAX)return {};
            ::uwvm2::utils::container::std_vector<::std::size_t> outgoing(costs.size()),offsets(costs.size()+1u),pending;
            for(auto const& edge:edges)
            {
                if(edge.caller>=costs.size()||edge.callee>=costs.size()||
                   outgoing[edge.caller]==SIZE_MAX||offsets[edge.callee+1u]==SIZE_MAX)return {};
                ++outgoing[edge.caller];++offsets[edge.callee+1u];
            }
            for(::std::size_t i{1u};i<offsets.size();++i)
            {if(offsets[i]>SIZE_MAX-offsets[i-1u])return {};offsets[i]+=offsets[i-1u];}
            ::uwvm2::utils::container::std_vector<::std::size_t> parents(edges.size()),positions(offsets),bounds(costs.begin(),costs.end());
            for(auto const& edge:edges)parents[positions[edge.callee]++]=edge.caller;
            for(::std::size_t i{};i<costs.size();++i)if(outgoing[i]==0u)pending.push_back(i);
            ::std::size_t consumed{},maximum{};
            while(!pending.empty())
            {
                auto const node=pending.back();pending.pop_back();++consumed;
                maximum=(::std::max)(maximum,bounds[node]);
                for(auto at=offsets[node];at!=offsets[node+1u];++at)
                {
                    auto const parent=parents[at];
                    if(bounds[node]>SIZE_MAX-costs[parent])return {};
                    bounds[parent]=(::std::max)(bounds[parent],costs[parent]+bounds[node]);
                    if(--outgoing[parent]==0u)pending.push_back(parent);
                }
            }
            return {true,consumed==costs.size(),maximum};
        }
        ::uwvm2::utils::container::std_vector<::uwvm2::utils::container::std_string> native_call_names_{};
        ::uwvm2::utils::container::std_vector<native_call_edge> native_call_edges_{};
        bool native_call_graph_known_{};
        [[nodiscard]] bool record_native_call_graph(::llvm::Module const& module)
        {
            native_call_names_.clear();native_call_edges_.clear();native_call_graph_known_=true;
            ::llvm::DenseMap<::llvm::Function const*,::std::size_t> indices;
            for(auto const& function:module)if(!function.isDeclaration())
            {
                auto const index=native_call_names_.size();
                if(!indices.try_emplace(::std::addressof(function),index).second)return false;
                native_call_names_.push_back(::uwvm2::utils::container::copy_string(function.getName()));
            }
            if(native_call_names_.empty())return false;
            ::std::size_t caller{};
            for(auto const& function:module)
            {
                if(function.isDeclaration())continue;
                for(auto const& block:function)for(auto const& instruction:block)
                    if(auto const* call=::llvm::dyn_cast<::llvm::CallBase>(&instruction))
                    {
                        if(call->isInlineAsm())continue; // Control admission only allows the memory barrier and fixed scalar MOVs.
                        auto const* callee=fixed_call_target(*call);
                        if(callee==nullptr){native_call_graph_known_=false;continue;}
                        if(callee->isDeclaration())continue; // Audited native host bridges have a separate stack boundary.
                        auto const found=indices.find(callee);
                        if(found==indices.end())return false;
                        native_call_edges_.push_back({caller,found->second});
                    }
                ++caller;
            }
            return caller==native_call_names_.size();
        }
        ::uwvm2::utils::container::std_vector<native_frame_record> native_frames_{};
        ::std::size_t maximum_fixed_frame_{},guest_fixed_stack_charge_{};
        ::std::size_t guest_native_stack_usable_bytes_{},compiler_native_stack_usable_bytes_{};
        void report_native_stack_budget(char const* scope) const noexcept
        {
            auto const mapping=world_->admission().limits().native_stack_bytes;
            auto const guards=mapping-guest_native_stack_usable_bytes_;
            ::fast_io::perrln("uwvm: [error] WASI Threads JIT requires ",guest_fixed_stack_charge_,
                " bytes of proven Guest native frames; --wasi-threads native-stack-bytes provides ",
                guest_native_stack_usable_bytes_," usable bytes. module=",module_index_," scope=",::fast_io::mnp::os_c_str(scope),
                " guard-bytes=",guards," largest-frame-with-call-bytes=",maximum_fixed_frame_+native_call_push,
                " call-depth-with-entry=",call_limit_+1u);
            if(guest_fixed_stack_charge_<=SIZE_MAX-guards)
            {
                auto const minimum=guest_fixed_stack_charge_+guards;
                // The CLI accepts stack mappings in multiples of 64 KiB.
                constexpr ::std::size_t mask{65535u};
                if(minimum<=SIZE_MAX-mask)
                    ::fast_io::perrln("uwvm: [error] WASI Threads minimum CLI native-stack-bytes=", (minimum+mask)&~mask);
            }
        }
        bool machine_stack_valid_{true};
        // This pass is inserted immediately BEFORE the trusted native printer in
        // THIS private native pipeline. It observes final, post-PEI machine
        // frames; it neither changes ordinary pipelines nor estimates from IR.
        class machine_stack_observer final:public ::llvm::MachineFunctionPass
        {
        public:
            static void operator delete(void* raw) noexcept
            { ::uwvm2::utils::allocator::fast_io_strict::native_strict_typed_global_allocator<machine_stack_observer>::deallocate(static_cast<machine_stack_observer*>(raw)); }
        private:

            ThreadedLlvmChild& owner_;
            inline static char pass_id_{};
        public:
            explicit machine_stack_observer(ThreadedLlvmChild& owner):MachineFunctionPass(pass_id_),owner_{owner}{}
            ::llvm::StringRef getPassName() const override{return "UWVM threaded final machine frame witness";}
            void getAnalysisUsage(::llvm::AnalysisUsage& usage) const override
            {MachineFunctionPass::getAnalysisUsage(usage);usage.setPreservesAll();}
            bool runOnMachineFunction(::llvm::MachineFunction& function) override
            {
                auto& owner=owner_;auto const& frame=function.getFrameInfo();
                auto const* registers=function.getSubtarget().getRegisterInfo();
                auto const* lowering=function.getSubtarget().getFrameLowering();
                auto const cap=owner.entries_.size()*2u+256u;
                auto const name=function.getName();
                if(!owner.machine_stack_valid_)return false;
                auto const realigned=registers!=nullptr&&registers->hasStackRealignment(function);
                auto const alignment=frame.getMaxAlign().value();
                bool const wide_vector=native_sysv_wide_vector_spills&&realigned&&(alignment==32u||alignment==64u)&&
                    lowering!=nullptr&&lowering->hasFP(function)&&lowering->getStackAlign().value()==16u;
                bool const bounded_realign=(native_fixed_v128_realign&&alignment==16u)||wide_vector;
                if(registers==nullptr||lowering==nullptr||name.empty()||name.size()>256u||
                   !function.getProperties().hasProperty(::llvm::MachineFunctionProperties::Property::NoVRegs)||
                   !function.getFunction().hasFnAttribute(::llvm::Attribute::NoRedZone)||
                   frame.hasVarSizedObjects()||frame.hasOpaqueSPAdjustment()||frame.getUnsafeStackSize()!=0u||
                   (alignment>16u&&!wide_vector)||(realigned&&!bounded_realign)||
                   owner.native_frames_.size()==cap)
                {owner.machine_stack_valid_=false;return false;}
                ::std::uint64_t transient=realigned?alignment-1u:0u;
                // X86FrameLowering::emitPrologue rounds the local area up after subtracting
                // saved registers from the recorded frame size. It also rounds SP down
                // after those pushes. Either operation may consume another alignment - 1.
                if(wide_vector)transient+=alignment-1u;
                if(!lowering->hasReservedCallFrame(function))
                {
                    // The pinned ARM EHABI backend emits fixed AAPCS call areas
                    // below the FP-backed frame for normal callee-pop calls.
                    // PEI's maximum precedes elimination of those setup pseudos.
                    // Charge the target-rounded extent outside .stack_sizes.
                    constexpr ::std::uint64_t call_alignment{8u};
                    auto const outgoing=frame.getMaxCallFrameSize();
                    if(!native_arm_bounded_call_frame||!frame.isMaxCallFrameSizeComputed()||
                       !lowering->hasFP(function)||lowering->getStackAlign().value()!=call_alignment||
                       outgoing>SIZE_MAX-transient-(call_alignment-1u))
                    {owner.machine_stack_valid_=false;return false;}
                    transient+=(outgoing+call_alignment-1u)&~(call_alignment-1u);
                }
                for(auto const& old:owner.native_frames_)if(old.name==name)
                {owner.machine_stack_valid_=false;return false;}
                owner.native_frames_.push_back({::uwvm2::utils::container::copy_string(name),UINT64_MAX,UINT64_MAX,frame.getStackSize(),UINT64_MAX,
                    transient});
                return false;
            }
        };
        class observed_native_pass_manager final:public ::llvm::legacy::PassManager
        {
            ThreadedLlvmChild& owner_;
            ::std::size_t printers_{};
        public:
            explicit observed_native_pass_manager(ThreadedLlvmChild& owner):owner_{owner}{}
            void add(::llvm::Pass* pass) override
            {
                // Keep outgoing stack arguments in the fixed frame measured by
                // the observer and .stack_sizes. The x86 size optimization can
                // turn those argument stores into pushes around individual calls.
                if constexpr(native_object_arch==::llvm::Triple::x86 || native_object_arch==::llvm::Triple::x86_64)
                {
                    if(pass->getPassName()=="X86 Optimize Call Frame")
                    {
                        delete pass; // The manager takes ownership in add().
                        return;
                    }
                }
                // Exact source-bound LLVM target pipeline stage, not a Guest name
                // or external callback authority. An unknown/renamed pipeline
                // fails coverage; no metadata-only success is manufactured.
                if(pass->getPassName()==::llvm::StringRef{native_printer.data(),native_printer.size()})
                {++printers_;::llvm::legacy::PassManager::add(::uwvm2::utils::allocator::fast_io_strict::object<machine_stack_observer>([&](machine_stack_observer* uwvm_allocated) { return ::new(static_cast<void*>(uwvm_allocated)) machine_stack_observer{owner_}; }));}
                ::llvm::legacy::PassManager::add(pass);
            }
            [[nodiscard]] bool valid() const noexcept
            {return printers_==1u&&owner_.machine_stack_valid_&&!owner_.native_frames_.empty();}
        };
        [[nodiscard]] bool check_static_stack_ir(::llvm::Module& module) noexcept
        {
            for(auto& function:module)
            {
                if(function.isDeclaration())continue;
                function.addFnAttr(::llvm::Attribute::NoRedZone);
                if(function.hasFnAttribute(::llvm::Attribute::Naked)||function.hasFnAttribute("split-stack"))return false;
                for(auto& block:function)for(auto& instruction:block)
                {
                    if(auto alloca=::llvm::dyn_cast<::llvm::AllocaInst>(&instruction))
                        if(!alloca->isStaticAlloca()||alloca->getAlign().value()>16u)return false;
                    if(auto call=::llvm::dyn_cast<::llvm::CallBase>(&instruction))
                    {
                        if(call->hasFnAttr(::llvm::Attribute::ReturnsTwice))return false;
                        auto callee=call->getCalledFunction();if(callee==nullptr)continue;
                        auto name=callee->getName();
                        if(name.starts_with("llvm.stacksave")||name.starts_with("llvm.stackrestore")||
                           name.starts_with("llvm.coro.")||name.starts_with("llvm.localescape")||
                           name.starts_with("llvm.localrecover"))return false;
                    }
                }
            }
            return true;
        }
        using native_frame_index=::llvm::SmallDenseMap<::llvm::StringRef,::std::size_t,8>;
        struct object_stack_shape
        {
            ::std::size_t maximum_frame{},acyclic_bytes{SIZE_MAX};
        };
        [[nodiscard]] bool check_static_stack_object(::llvm::object::ObjectFile const& object,
            native_frame_index& by_name,object_stack_shape& shape)
        {
            if(!machine_stack_valid_||native_frames_.empty())return false;
            auto cap=entries_.size()*2u+256u;
            by_name.reserve(native_frames_.size());
            for(::std::size_t i{};i<native_frames_.size();++i)
                if(!by_name.try_emplace(::uwvm2::runtime::compiler::llvm_jit::fast_io_support::ref(native_frames_[i].name),i).second)return false;
            ::std::size_t actual_functions{};
            for(auto const& symbol:object.symbols())
            {
                auto flags=symbol.getFlags();if(!flags){::llvm::consumeError(flags.takeError());return false;}
                if(*flags&::llvm::object::SymbolRef::SF_Undefined)continue;
                auto type=symbol.getType();if(!type){::llvm::consumeError(type.takeError());return false;}
                if(*type!=::llvm::object::SymbolRef::ST_Function)continue;
                auto name=symbol.getName();auto section=symbol.getSection();auto value=symbol.getValue();
                if(!name){::llvm::consumeError(name.takeError());return false;}
                if(!section){::llvm::consumeError(section.takeError());return false;}
                if(!value){::llvm::consumeError(value.takeError());return false;}
                if(name->empty()||name->size()>256u||*section==object.section_end()||!(*section)->isText()||++actual_functions>cap)return false;
                auto const found=by_name.find(*name);
                if(found==by_name.end())return false; // Every actual body must have a final MFI witness.
                auto& frame=native_frames_[found->second];
                if(frame.section!=UINT64_MAX)return false;
                frame.section=(*section)->getIndex();frame.offset=*value;
            }
            if(actual_functions!=native_frames_.size())return false;
            for(auto const& frame:native_frames_)if(frame.section==UINT64_MAX)return false;
            ::std::size_t records{};
            for(auto const& section:object.sections())
            {
                auto name=section.getName();if(!name){::llvm::consumeError(name.takeError());return false;}
                if(*name!=".stack_sizes")continue;
                auto data=section.getContents();if(!data){::llvm::consumeError(data.takeError());return false;}
                struct raw_record{::std::uint64_t offset{},bytes{},implicit_addend{};bool relocated{};};
                ::uwvm2::utils::container::std_vector<raw_record> parsed;
                ::std::size_t at{};
                while(at<data->size())
                {
                    auto start=at;if(data->size()-at<native_address_bytes)return false;
                    // ELF64 uses explicit RELA addends; ELF32 uses the checked
                    // in-place REL addend. Both resolve to an exact text symbol.
                    ::std::uint64_t implicit{};
                    for(unsigned i{};i<native_address_bytes;++i)
                        implicit|=static_cast<::std::uint64_t>(static_cast<unsigned char>((*data)[at+i]))<<(8u*i);
                    if(native_stack_rela&&implicit!=0u)return false;
                    at+=native_address_bytes;::std::uint64_t bytes{};unsigned shift{};bool ended{};
                    for(unsigned i{};i<10u&&at<data->size();++i)
                    {
                        auto value=static_cast<unsigned char>((*data)[at++]);
                        if(shift==63u&&(value&0x7fu)>1u)return false;
                        bytes|=static_cast<::std::uint64_t>(value&0x7fu)<<shift;
                        if(!(value&0x80u)){ended=true;break;}shift+=7u;
                    }
                    if(!ended||bytes>SIZE_MAX||++records>cap)return false;
                    parsed.push_back({start,bytes,implicit,false});
                }
                ::std::size_t relocation_sections{};
                for(auto const& relocation_section:object.sections())
                {
                    auto target=relocation_section.getRelocatedSection();
                    if(!target){::llvm::consumeError(target.takeError());return false;}
                    if(*target==object.section_end()||(*target)->getIndex()!=section.getIndex())continue;
                    if(++relocation_sections!=1u||::llvm::object::ELFSectionRef{relocation_section}.getType()!=
                        (native_stack_rela?::llvm::ELF::SHT_RELA : ::llvm::ELF::SHT_REL))return false;
                    for(auto const& relocation:relocation_section.relocations())
                    {
                        if(relocation.getType()!=native_stack_relocation)return false;
                        // Decoding advances by one full record, so offsets are strictly increasing.
                        auto const slot=relocation.getOffset();
                        auto record=::std::lower_bound(parsed.begin(),parsed.end(),slot,
                            [](raw_record const& row,::std::uint64_t wanted){return row.offset<wanted;});
                        if(record==parsed.end()||record->offset!=slot||record->relocated)return false;
                        auto symbol=relocation.getSymbol();if(symbol==object.symbol_end())return false;
                        auto symbol_section=symbol->getSection();auto value=symbol->getValue();
                        if(!symbol_section){::llvm::consumeError(symbol_section.takeError());return false;}
                        if(!value){::llvm::consumeError(value.takeError());return false;}
                        auto addend=record->implicit_addend;
                        if constexpr(native_stack_rela)
                        {
                            auto explicit_addend=::llvm::object::ELFRelocationRef{relocation}.getAddend();
                            if(!explicit_addend){::llvm::consumeError(explicit_addend.takeError());return false;}
                            if(*explicit_addend<0)return false;
                            addend=static_cast<::std::uint64_t>(*explicit_addend);
                        }
                        if(*symbol_section==object.section_end()||!(*symbol_section)->isText()||
                           addend>UINT64_MAX-*value)return false;
                        auto offset=*value+addend;
                        if(offset>=(*symbol_section)->getSize())return false;
                        bool found{};
                        auto const section_index=(*symbol_section)->getIndex();
                        for(auto& frame:native_frames_)if(frame.section==section_index&&frame.offset==offset)
                        {
                            if(frame.object_bytes!=UINT64_MAX||frame.bytes!=record->bytes)return false;
                            frame.object_bytes=record->bytes;found=true;
                        }
                        if(!found)return false;record->relocated=true;
                    }
                }
                if(relocation_sections!=1u)return false;
                for(auto const& record:parsed)if(!record.relocated)return false;
            }
            for(auto const& frame:native_frames_)
            {
                if(frame.object_bytes==UINT64_MAX||frame.bytes!=frame.object_bytes||frame.bytes>SIZE_MAX)return false;
                if(frame.transient_bytes>SIZE_MAX-frame.bytes)return false;
                shape.maximum_frame=(::std::max)(shape.maximum_frame,static_cast<::std::size_t>(frame.bytes+frame.transient_bytes));
            }
            // SysV x86 CALL pushes one native pointer (4/8 bytes). Arm BL
            // pushes nothing; saved LR bytes are already in the final MFI.
            // Fixed realignment and ARM outgoing call areas are charged above
            // without changing the exact object witness. Unbounded stack shapes
            // and unexpected outgoing call frames fail the machine observation.
            // enter() rejects depth > limit only after that callee's prologue:
            // charge limit+1, including its unsuccessful entry. Native Host/
            // run_entry/compiler stacks remain SEPARATE, unproven boundaries.
            constexpr ::std::size_t return_address=native_call_push;
            if(shape.maximum_frame>SIZE_MAX-return_address)return false;
            if(native_call_graph_known_&&native_call_names_.size()==native_frames_.size())
            {
                ::uwvm2::utils::container::std_vector<::std::size_t> costs(native_call_names_.size());
                ::uwvm2::utils::container::std_vector<bool> seen(native_call_names_.size());
                ::llvm::StringMap<::std::size_t> indices;
                for(::std::size_t i{};i<native_call_names_.size();++i)
                    if(!indices.try_emplace(::uwvm2::runtime::compiler::llvm_jit::fast_io_support::ref(native_call_names_[i]),i).second)return false;
                for(auto const& frame:native_frames_)
                {
                    auto const found=indices.find(::uwvm2::runtime::compiler::llvm_jit::fast_io_support::ref(frame.name));
                    if(found==indices.end()||seen[found->second])return false;
                    if(frame.bytes>SIZE_MAX-frame.transient_bytes||
                       frame.bytes+frame.transient_bytes>SIZE_MAX-return_address)return false;
                    costs[found->second]=static_cast<::std::size_t>(frame.bytes+frame.transient_bytes)+return_address;
                    seen[found->second]=true;
                }
                auto const bound=prove_acyclic_stack(costs,native_call_edges_);
                if(!bound.valid)return false;
                if(bound.acyclic)shape.acyclic_bytes=bound.bytes;
            }
            return true;
        }
        [[nodiscard]] bool apply_object_stack_shape(object_stack_shape const& shape) noexcept
        {
            maximum_fixed_frame_=shape.maximum_frame;
            if(maximum_fixed_frame_>SIZE_MAX-native_call_push||call_limit_==SIZE_MAX)return false;
            auto const frame_charge=maximum_fixed_frame_+native_call_push;
            auto const depth=call_limit_+1u;
            auto const depth_bound=frame_charge>SIZE_MAX/depth?SIZE_MAX:frame_charge*depth;
            guest_fixed_stack_charge_=(::std::min)(depth_bound,shape.acyclic_bytes);
            return guest_fixed_stack_charge_!=SIZE_MAX;
        }
#pragma pop_macro("R_ARM_ABS32")
#pragma pop_macro("R_AARCH64_ABS64")
#pragma pop_macro("R_386_32")
#pragma pop_macro("SHT_REL")
#pragma pop_macro("R_X86_64_64")
#pragma pop_macro("SHT_RELA")
