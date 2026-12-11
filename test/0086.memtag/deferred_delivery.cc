#include <uwvm2/runtime/memtag/deferred.h>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>
namespace mt=uwvm2::extension::memtag;
namespace delivery=uwvm2::runtime::memtag::deferred;
static void require(bool value) { if(!value) { std::abort(); } }
static delivery::fault evidence(std::uint64_t memory)
{ return {{mt::access_error::tag_mismatch,32,2,0xa5,0xb5},UINT64_C(0xa500000000000020),memory,3,7,19,0}; }

int main(int argc,char** argv)
{
    if(argc==2 && (std::strcmp(argv[1],"fault")==0 || std::strcmp(argv[1],"prior-fault")==0))
    {
        if(std::strcmp(argv[1],"prior-fault")==0)
        {
            // A deferred fault racing an already published terminal record
            // cannot replace that record's selected process exit status.
            uwvm2::runtime::diagnostic::crash::report(
                uwvm2::runtime::diagnostic::crash::category::unreachable,"earlier terminal fault");
        }
        mt::selected_fault_delivery.store(mt::fault_delivery::software_async);
        mt::asynchronous_worker_count.store(4);
        delivery::entry_scope entry;require(entry.enter());
        delivery::set_origin(3,7,19);
        auto value=evidence(2);
        auto result=delivery::defer_if_requested(value.access,value.raw_pointer,value.memory_index);
        // ASYNC permits the access, but the next draining boundary must stop
        // this process with 122. A return of zero would fail the VM contract.
        require(static_cast<bool>(result));
        delivery::poll(true);return 99;
    }
    auto original=evidence(2);
    require(delivery::defer_if_requested(original.access,original.raw_pointer,2).error==mt::access_error::tag_mismatch);
    {
        delivery::pool fallback;
        auto target=std::make_shared<delivery::stream>();
        fallback.submit(target,original);original.access.pointer_tag=0;
        delivery::fault out{};require(delivery::pool::drain(target,out));
        require(out.access.pointer_tag==0xa5 && out.memory_index==2 && out.sequence==0);
        require(!fallback.start(0) && !fallback.start(33));
    }
    std::uint64_t total{};
    for(unsigned count:{1u,2u,4u,8u})
    {
        delivery::pool workers;require(workers.start(count));
        require(workers.start(count));require(!workers.start(count==1 ? 2 : 1));
        auto shared=std::make_shared<delivery::stream>();
        std::array<std::shared_ptr<delivery::stream>,8> streams;
        for(auto& stream:streams) { stream=std::make_shared<delivery::stream>(); }
        std::vector<std::thread> producers;
        for(unsigned thread{};thread!=8;++thread)
            producers.emplace_back([&,thread]
            {
                for(unsigned n{};n!=4096;++n)
                {
                    auto copy=evidence(thread);
                    workers.submit(streams[thread],copy);workers.submit(shared,copy);
                    copy.access.pointer_tag=0;copy.module_id=999;
                }
            });
        for(auto& producer:producers) { producer.join(); }
        delivery::fault out{};
        require(delivery::pool::drain(shared,out));
        require(out.sequence==0 && out.module_id==3 && out.access.pointer_tag==0xa5);
        require(shared->pending==0 && shared->next_sequence==32768);
        for(unsigned thread{};thread!=8;++thread)
        {
            require(delivery::pool::drain(streams[thread],out));
            require(out.sequence==0 && out.memory_index==thread && out.function_index==7 && out.wasm_offset==19);
            require(streams[thread]->pending==0 && streams[thread]->next_sequence==4096);
        }
        total+=65536;
    }
    mt::selected_fault_delivery.store(mt::fault_delivery::software_async);
    {
        delivery::entry_scope outer;require(outer.enter());
        { delivery::entry_scope inner;require(inner.enter());require(delivery::entry_depth==2); }
        require(delivery::entry_depth==1);
        auto result=original.access;result.error=mt::access_error::out_of_bounds;
        require(delivery::defer_if_requested(result,0,0).error==mt::access_error::out_of_bounds);
    }
    require(!delivery::active_stream && delivery::entry_depth==0);
    {
        unsigned delivered{};
        delivery::execution_fault_receiver receiver{&delivered,[](void* context,delivery::fault const& value) noexcept
        {
            ++*static_cast<unsigned*>(context);
            require(value.memory_index==2 && value.module_id==3 && value.wasm_offset==19);
            // Delivery is outside the queue/stream mutex and all native memory
            // leases. A second drain is safe and does not redispatch the fault.
            delivery::fault copy{};require(delivery::pool::drain(delivery::active_stream,copy));
        }};
        {
            delivery::execution_fault_scope selected{&receiver};
            delivery::entry_scope entry;require(entry.enter());delivery::set_origin(3,7,19);
            auto value=evidence(2);
            require(static_cast<bool>(delivery::defer_if_requested(value.access,value.raw_pointer,2)));
            require(!delivery::poll(true)&&receiver.stopped&&delivered==1);
            require(!delivery::poll(true)&&delivered==1);
            entry.finish();require(delivered==1 && !delivery::active_stream);
        }
        require(!delivery::controlled_fault_delivery()&&delivery::poll());
    }
    // Feature decoding is a pure UAPI capability decision, never CPU branding.
    static_assert(!mt::hardware_mte::decode_capabilities(0, 0).checked_mappings);
    static_assert(!mt::hardware_mte::decode_capabilities(0, 3).checked_mappings);
    static_assert(!mt::hardware_mte::can_select_hardware_backend(
        mt::hardware_mte::decode_capabilities(0, 0), mt::owner_backend::automatic, true, false, false));

    constexpr auto tier1_mte2{mt::hardware_mte::decode_capabilities(mt::hardware_mte::hwcap2_mte, 0)};
    static_assert(tier1_mte2.checked_mappings && tier1_mte2.minimum_architectural_version == 2 && !tier1_mte2.store_only_checking);
    static_assert(mt::hardware_mte::can_select_hardware_backend(tier1_mte2, mt::owner_backend::automatic, true, false, false));
    static_assert(!mt::hardware_mte::can_select_hardware_backend(tier1_mte2, mt::owner_backend::automatic, true, false, true));
    static_assert(!mt::hardware_mte::can_select_hardware_backend(tier1_mte2, mt::owner_backend::arm_mte, true, false, true));

    constexpr auto tier3_mte3{mt::hardware_mte::decode_capabilities(mt::hardware_mte::hwcap2_mte | mt::hardware_mte::hwcap2_mte3, 0)};
    static_assert(tier3_mte3.minimum_architectural_version == 3 && tier3_mte3.asymmetric_faults);
    static_assert(!mt::hardware_mte::can_select_hardware_backend(tier3_mte3, mt::owner_backend::automatic, true, false, true));

    constexpr auto tier4_far_only{mt::hardware_mte::decode_capabilities(mt::hardware_mte::hwcap2_mte, mt::hardware_mte::hwcap3_mte_far)};
    static_assert(tier4_far_only.minimum_architectural_version == 4 && tier4_far_only.tagged_fault_address && !tier4_far_only.store_only_checking);
    static_assert(!mt::hardware_mte::can_select_hardware_backend(tier4_far_only, mt::owner_backend::automatic, true, false, true));

    constexpr auto tier4_full{mt::hardware_mte::decode_capabilities(
        mt::hardware_mte::hwcap2_mte | mt::hardware_mte::hwcap2_mte3,
        mt::hardware_mte::hwcap3_mte_far | mt::hardware_mte::hwcap3_mte_store_only)};
    static_assert(tier4_full.minimum_architectural_version == 4 && tier4_full.tagged_fault_address &&
                  tier4_full.store_only_checking && tier4_full.asymmetric_faults);
    static_assert(mt::hardware_mte::can_select_hardware_backend(tier4_full, mt::owner_backend::automatic, true, false, true));
    static_assert(mt::hardware_mte::can_select_hardware_backend(tier4_full, mt::owner_backend::arm_mte, true, false, true));

    // Apple Silicon EMTE (FEAT_MTE4 on M5/A19): unentitled POSIX mmap vs entitled Mach VM.
    constexpr auto darwin_emte_unentitled{mt::hardware_mte::decode_darwin_emte_capabilities(true, true, true, true, true, false, 64u)};
    static_assert(darwin_emte_unentitled.darwin_emte_detected && darwin_emte_unentitled.minimum_architectural_version == 4 &&
                  darwin_emte_unentitled.tagged_fault_address && darwin_emte_unentitled.canonical_tags &&
                  darwin_emte_unentitled.no_address_tags && !darwin_emte_unentitled.asymmetric_faults &&
                  !darwin_emte_unentitled.checked_mappings && !darwin_emte_unentitled.store_only_checking &&
                  darwin_emte_unentitled.dczid_block_bytes == 64u);
    static_assert(!mt::hardware_mte::can_select_hardware_backend(darwin_emte_unentitled, mt::owner_backend::automatic, true, false, false));
    static_assert(!mt::hardware_mte::can_select_hardware_backend(darwin_emte_unentitled, mt::owner_backend::arm_mte, true, false, false));

    constexpr auto darwin_emte_entitled{mt::hardware_mte::decode_darwin_emte_capabilities(true, true, true, true, true, true, 64u)};
    static_assert(darwin_emte_entitled.checked_mappings && darwin_emte_entitled.store_only_checking &&
                  mt::hardware_mte::can_select_hardware_backend(darwin_emte_entitled, mt::owner_backend::automatic, true, false, true));

    require(!mt::hardware_mte::decode_capabilities(0, 3).checked_mappings);
    require(tier1_mte2.minimum_architectural_version == 2);
    require(tier3_mte3.minimum_architectural_version == 3);
    require(tier4_full.minimum_architectural_version == 4 && tier4_full.tagged_fault_address && tier4_full.store_only_checking);
    require(darwin_emte_unentitled.darwin_emte_detected && !darwin_emte_unentitled.checked_mappings);
    std::printf("PASS: %llu copied fault records; 1/2/4/8 workers, 8 concurrent producers; scoped lifecycle and MTE Tiers 0-4/EMTE capability checks\n",
        static_cast<unsigned long long>(total));
}
