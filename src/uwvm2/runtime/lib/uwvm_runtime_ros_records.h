// Included inside uwvm2::runtime::lib with the preload and replay helpers in scope.
namespace
{
    // Only VM-owned untagged memory needs no descriptor or provider callback.
    // Keep the checked scalar path for imported, tagged, threaded and journaled
    // calls. The backend snapshot pins an ordinary owner only for one operation.
    [[nodiscard]] inline native_memory_t const* plain_ros_record_memory(::std::size_t index) noexcept
    {
#if defined(UWVM_IMPORT_ROSV2)
# if UWVM2_HAS_THREADED_PROFILE_HOST_API
        if(threaded_profile::has_active_host_call()) return nullptr;
# endif
# if defined(UWVM_RUNTIME_LLVM_JIT) && defined(UWVM_UTILS_HAS_FAST_IO_NATIVE_THREAD)
        if(checkpoint_replay_selected.load(::std::memory_order_acquire) || g_runtime.checkpoint_profile) return nullptr;
# endif
        auto const& context{get_preload_call_context()};
        if(!context.trusted_ros_call || context.capi_function || context.module_id >= g_runtime.modules.size()) return nullptr;
        auto const* module{g_runtime.modules.index_unchecked(context.module_id).runtime_module};
        if(!module || !requested_preload_memory_rights(context.preload_module_memory_attribute,index).allow_access) return nullptr;
        auto const imports{module->imported_memory_vec_storage.size()};
        if(index < imports || index - imports >= module->local_defined_memory_vec_storage.size()) return nullptr;
        auto const& memory{module->local_defined_memory_vec_storage.index_unchecked(index - imports).memory};
        if(!memory.memtag_shadow.ignored_bits()) return ::std::addressof(memory);
#else
        (void)index;
#endif
        return nullptr;
    }

    [[nodiscard]] inline constexpr bool ros_record_overlap(::std::uint64_t a, ::std::size_t an,
                                                           ::std::uint64_t b, ::std::size_t bn) noexcept
    {
        return an && bn && (a <= b ? b - a < an : a - b < bn);
    }

    [[nodiscard]] inline constexpr bool disjoint_ros_record(rosv2_memory_span input, rosv2_memory_span output,
                                                            ::std::uint64_t length, bool disjoint_io) noexcept
    {
        return !ros_record_overlap(input.offset,input.size,length,8u) &&
               !ros_record_overlap(output.offset,output.size,length,8u) &&
               (!disjoint_io || !ros_record_overlap(input.offset,input.size,output.offset,output.size));
    }

    template<bool Write, typename Buffer>
    [[nodiscard]] inline bool copy_ros_record_bytes(::std::byte* begin, ::std::size_t extent,
        ::std::uint64_t offset, Buffer* buffer, ::std::size_t size) noexcept
    {
        ::std::size_t checked{};
        if(!validate_preload_copy_range(extent,offset,size,checked)) return false;
        if(!size) return true;
        if(!begin || !buffer) return false;
        if constexpr(Write) ::std::memcpy(begin + checked,buffer,size);
        else ::std::memcpy(buffer,begin + checked,size);
        return true;
    }

    // An ordinary local memory can validate and copy from one pinned extent.
    // Imported and tagged memories keep their own normalization and read callbacks.
    template<bool Copy>
    bool prepare_ros_record(::std::size_t index, rosv2_memory_span request, rosv2_memory_span output,
                            ::std::uint64_t length, bool disjoint_io, void* destination) noexcept
    {
        if constexpr(Copy) { if(request.size && !destination) return false; }
        if(auto const* native{plain_ros_record_memory(index)})
        {
            if(!disjoint_ros_record(request,output,length,disjoint_io))return false;
            if(with_native_preload_copy_access(*native,[&](::std::byte* begin,::std::size_t extent) noexcept
            {
                ::std::size_t start{}, checked{};
                if((!begin && extent) || !validate_preload_copy_range(extent,request.offset,request.size,start) ||
                   !validate_preload_copy_range(extent,output.offset,output.size,checked) ||
                   !validate_preload_copy_range(extent,length,8u,checked)) return false;
                if constexpr(Copy) { if(request.size) ::std::memcpy(destination,begin+start,request.size); }
                return true;
            })) return true;
        }
        // A concurrent grow can make the scalar validation succeed. Preserve
        // the original guest address (including any tag) for the checked read.
        auto original=request.offset;
        return preload_memory_normalize_range_host_api(index,request.offset,request.size,request.offset) &&
               preload_memory_normalize_range_host_api(index,output.offset,output.size,output.offset) &&
               preload_memory_normalize_range_host_api(index,length,8u,length) &&
               disjoint_ros_record(request,output,length,disjoint_io) &&
               (!Copy || !request.size || preload_memory_read_host_api(index,original,destination,request.size));
    }
}

extern "C++" bool rosv2_validate_record_host_api(::std::size_t index, rosv2_memory_span request,
    rosv2_memory_span output, ::std::uint64_t length, bool disjoint_io) noexcept
{
    return prepare_ros_record<false>(index,request,output,length,disjoint_io,nullptr);
}

extern "C++" bool rosv2_read_record_host_api(::std::size_t index, rosv2_memory_span request,
    rosv2_memory_span output, ::std::uint64_t length, void* destination) noexcept
{
    return prepare_ros_record<true>(index,request,output,length,false,destination);
}

extern "C++" bool rosv2_memory_read_host_api(::std::size_t index, ::std::uint64_t offset, void* destination, ::std::size_t size) noexcept
{
    if(auto const* native{plain_ros_record_memory(index)})
        return with_native_preload_copy_access(*native,[&](::std::byte* begin,::std::size_t extent) noexcept
        { return copy_ros_record_bytes<false>(begin,extent,offset,destination,size); });
    return preload_memory_read_host_api(index,offset,destination,size);
}

extern "C++" bool rosv2_memory_write_host_api(::std::size_t index, ::std::uint64_t offset, void const* source, ::std::size_t size) noexcept
{
    if(auto const* native{plain_ros_record_memory(index)})
        return with_native_preload_copy_access(*native,[&](::std::byte* begin,::std::size_t extent) noexcept
        { return copy_ros_record_bytes<true>(begin,extent,offset,source,size); });
    return preload_memory_write_host_api(index,offset,source,size);
}

extern "C++" bool rosv2_memory_write_result_host_api(::std::size_t index, ::std::uint64_t length,
    ::std::uint64_t output, void const* source, ::std::size_t size) noexcept
{
    ::std::array<::std::uint8_t,8u> count;
    for(::std::size_t i{}; i<count.size(); ++i)
        count[i]=static_cast<::std::uint8_t>(static_cast<::std::uint64_t>(size) >> (i*8u));
    if(auto const* native{plain_ros_record_memory(index)})
        return with_native_preload_copy_access(*native,[&](::std::byte* begin,::std::size_t extent) noexcept
        {
            return copy_ros_record_bytes<true>(begin,extent,length,count.data(),count.size()) &&
                   (!size || copy_ros_record_bytes<true>(begin,extent,output,source,size));
        });
    return preload_memory_write_host_api(index,length,count.data(),count.size()) &&
           (!size || preload_memory_write_host_api(index,output,source,size));
}
