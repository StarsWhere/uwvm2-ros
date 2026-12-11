// Included INSIDE mmap_memory_t. Only explicit threaded profile calls it.
// A real source-generation execution lease owns memory/mutex until physical join.
#if defined(__linux__) && defined(UWVM_UTILS_HAS_FAST_IO_NATIVE_THREAD)
        [[nodiscard]] threaded_grow_result grow_threaded_profile(::std::size_t delta_pages,
            ::std::size_t original_maximum_bytes,::uwvm2::utils::thread::stop_token cancellation) noexcept
        {
            using phase=threaded_grow_status;threaded_grow_result result{};
            // The logical byte count and its rounded OS commit boundary can
            // differ. Rollback must preserve every page containing live bytes.
            if(memory_begin==nullptr||memory_length_p==nullptr||growing_mutex_p==nullptr||
               (custom_page_size_log2!=0u && custom_page_size_log2!=16u)||(status!=mmap_memory_status_t::wasm32&&status!=mmap_memory_status_t::wasm64))
                return result;
            auto const [page_size,known_page]=::uwvm2::object::memory::platform_page::get_platform_page_size();
            if(!known_page||page_size==0u||page_size>65536u||!::std::has_single_bit(page_size))return result;
            // Fast_io's Linux native mutex exposes the actual pthread mutex.
            // Direct trylock distinguishes EBUSY from a broken native object;
            // no unchecked bool grants allocation or execution authority.
            for(;;)
            {
                if(cancellation.stop_requested()){result.status=phase::cancelled;return result;}
                auto const error=::pthread_mutex_trylock(::std::addressof(growing_mutex_p->mutex));
                if(error==0)break;
                if(error!=EBUSY){result.os_error=error;return result;}
                ::sched_yield(); // recheck actual token, never futex-block here
            }
            struct unlock final
            {
                ::pthread_mutex_t* actual;
                ~unlock(){if(::pthread_mutex_unlock(actual)!=0)::std::terminate();}
            } held{::std::addressof(growing_mutex_p->mutex)};
            if(cancellation.stop_requested()){result.status=phase::cancelled;return result;}
            auto const old=memory_length_p->load(::std::memory_order_seq_cst);
            result.old_length=old;result.old_pages=old>>custom_page_size_log2;
            auto const base=reinterpret_cast<::std::uintptr_t>(memory_begin);
            if((old&((::std::size_t{1}<<custom_page_size_log2)-1u))!=0u||(base&(page_size-1u))!=0u||old>reservation_limit_bytes||
               base>UINTPTR_MAX-old)
                return result;
#if SIZE_MAX > UINT32_MAX
            // A 32-bit native length cannot exceed the wasm32 4 GiB limit.
            // Keep the independent Wasm bound on wider host address spaces.
            if(status==mmap_memory_status_t::wasm32&&old > UINT64_C(4294967296)) { return result; }
#endif
            auto maximum=(::std::min)(original_maximum_bytes,reservation_limit_bytes);
            if constexpr(sizeof(::std::size_t)>=8u)if(status==mmap_memory_status_t::wasm32)maximum=(::std::min)(maximum,static_cast<::std::size_t>(UINT64_C(4294967296)));
            if(old>maximum)return result;
            if(delta_pages>(SIZE_MAX>>custom_page_size_log2)){result.status=phase::limit;return result;}
            auto const delta=delta_pages<<custom_page_size_log2;
            if(delta>maximum-old){result.status=phase::limit;return result;}
            auto const next=old+delta;result.attempted_length=next;
            if(next>SIZE_MAX-(page_size-1u))return result;
            auto const old_commit{(old+page_size-1u)&~(page_size-1u)};
            auto const next_commit{(next+page_size-1u)&~(page_size-1u)};
            if(next_commit>mapped_reservation_bytes || base>UINTPTR_MAX-next_commit)return result;
            if(delta==0u){result.status=phase::success;return result;}
            ::uwvm2::utils::allocator::resource::resize_transaction<::uwvm2::utils::allocator::resource::pool::memory>
                allocation_change{allocation_charge,next_commit};
            if(!allocation_change){result.status=phase::limit;return result;}
            if(memtag_shadow.ignored_bits())
            {
                auto const shadow_error{memtag_shadow.prepare_growth(next)};
                if(shadow_error != ::uwvm2::extension::memtag::storage_error::none)
                {
                    result.status = shadow_error == ::uwvm2::extension::memtag::storage_error::capacity_exceeded ||
                                    shadow_error == ::uwvm2::extension::memtag::storage_error::address_not_representable
                                    ? phase::limit : phase::commit_failed;
                    return result;
                }
            }
            auto* begin=memory_begin+old_commit;
            auto const commit_bytes{next_commit-old_commit};
            if(commit_bytes && details::threaded_profile_mprotect(begin,commit_bytes,PROT_READ|PROT_WRITE|\
                ::uwvm2::extension::memtag::hardware_mte::protection_for(memtag_shadow.hardware_active()))!=0)
            {
                result.os_error=errno;
                // POSIX may partially change permissions before an error.
                // No length publication. All admitted software accesses retain
                // old logical length; Root forbids old-engine/source reuse.
                if(details::threaded_profile_mprotect(begin,commit_bytes,PROT_NONE)!=0)
                {
                    result.rollback_error=errno;result.tainted=true;
                    result.status=phase::rollback_failed;return result;
                }
                result.status=phase::commit_failed;return result;
            }
            // A stop racing after commit does not roll back a real Wasm grow
            // effect. Publish once; mandatory post-call probe prevents more work.
            allocation_change.commit();
            ::uwvm2::utils::allocator::sanitizer_mapping::accessible(memory_begin+old,delta);
            memory_length_p->store(next,::std::memory_order_seq_cst);
            result.status=phase::success;return result;
        }
#endif
