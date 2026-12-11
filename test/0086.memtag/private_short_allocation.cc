// Compare the native private shortcut with its complete diagnostic fallback.
#include <uwvm2/utils/macro/push_macros.h>
#include <uwvm2/runtime/memtag/impl.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace mt = uwvm2::extension::memtag;
namespace rt = uwvm2::runtime::memtag;
namespace linear = uwvm2::object::memory::linear;
using op = mt::opcode;

static void check(bool ok, unsigned line)
{
    if(!ok) { std::fprintf(stderr,"private short allocation assertion at %u\n",line); std::abort(); }
}
#define CHECK(...) check(static_cast<bool>((__VA_ARGS__)),__LINE__)

#if defined(__linux__)
static void buffer_word(std::uint16_t word)
{
    auto& buffer{rt::details::entropy_buffer};
    buffer.bytes.fill(0xffu);
    buffer.bytes[0]=static_cast<std::uint8_t>(word);
    buffer.bytes[1]=static_cast<std::uint8_t>(word >> 8u);
    buffer.position=0u;
}

template<typename Address>
static void cases()
{
    using view = mt::shadow_view<Address,false>;
    constexpr auto width{sizeof(Address)==4u ? mt::address_width::i32 : mt::address_width::i64};
    constexpr Address address{24u*16u};
    constexpr auto status{sizeof(Address)==4u ? linear::mmap_memory_status_t::wasm32 : linear::mmap_memory_status_t::wasm64};
    linear::mmap_memory_t candidate{65536u,status},reference{65536u,status};
    for(auto* owner : {&candidate,&reference})
    {
        owner->init_by_page_count(1,1);
        CHECK(owner->enable_memtag(width,false,4u,mt::owner_backend::software) == mt::storage_error::none);
        auto& directory{owner->memtag_shadow.allocation_directory()};
        auto const shadow{owner->memtag_shadow.template view<Address>(65536u)};
        // The left window begins in a reservation that started earlier. The
        // right window includes an active allocation and an independent raw tag.
        CHECK(directory.add_private({17,20,2,0,false,false}));
        CHECK(directory.add_private({32,32,4,0,true,false}));
        CHECK(shadow.store(view::insert(32u*16u,4u),16u));
        CHECK(shadow.store(view::insert(33u*16u,6u),16u));
        CHECK(shadow.store(view::insert(21u*16u,3u),16u));
    }
    auto& directory{candidate.memtag_shadow.allocation_directory()};
    auto const shadow{candidate.memtag_shadow.template view<Address>(65536u)};
    auto& used{rt::details::entropy_buffer.position};
    for(Address length{16u}; length<=128u; length+=16u)
    {
        // Include a rejected zero word and ranks throughout the legal palette.
        for(unsigned sample{}; sample<=256u; ++sample)
        {
            auto const word{static_cast<std::uint16_t>((65535u*sample)/256u)};
            buffer_word(word);
            auto const expected{rt::execute_private_allocation<op::claimz>(reference,address,length)};
            auto const expected_used{used};
            CHECK(expected);
            buffer_word(word);
            std::fill_n(candidate.memory_begin+address-1u,length+2u,std::byte{0x5a});
            Address tagged{};
            auto const quick{rt::try_short_private_allocation<op::claimz>(candidate,address,length,tagged)};
            CHECK(quick == (expected_used == 2u));
            if(!quick)
            {
                CHECK(used==0u && directory.exact(24u,24u+length/16u-1u)==nullptr && shadow.check(address,0u,length));
                CHECK(candidate.memory_begin[address]==std::byte{0x5a});
                auto const complete{rt::execute_private_allocation<op::claimz>(candidate,address,length)};
                CHECK(complete);
                tagged=complete.value;
            }
            CHECK(tagged==expected.value && used==expected_used && shadow.check(tagged,0u,length));
            CHECK(std::all_of(candidate.memory_begin+address,candidate.memory_begin+address+length,
                              [](std::byte b) { return b==std::byte{}; }));
            CHECK(candidate.memory_begin[address-1u]==std::byte{0x5a} && candidate.memory_begin[address+length]==std::byte{0x5a});
            Address parent{};
            CHECK(rt::try_short_private_allocation<op::release>(candidate,tagged,length,parent));
            CHECK(parent==address && shadow.check(address,0u,length) && used==expected_used);
            CHECK(rt::execute_private_allocation<op::release>(reference,expected.value,length));
        }
    }

    // Failures precede all mutations and the general transition locates the
    // first bad granule even when another tag is wrong further into the range.
    buffer_word(0xffffu);
    Address tagged{},unused{};
    CHECK(rt::try_short_private_allocation<op::claim>(candidate,address,Address{64u},tagged));
    auto const* record{directory.exact(24u,27u)};
    CHECK(record);
    for(unsigned first{}; first!=4u; ++first)
    {
        CHECK(shadow.store(address+16u*first,64u-16u*first));
        CHECK(!rt::try_short_private_allocation<op::release>(candidate,tagged,Address{64u},unused));
        auto const failure{rt::execute_private_allocation<op::release>(candidate,tagged,Address{64u})};
        CHECK(failure.error==mt::operation_error::memory_access && failure.access.error==mt::access_error::tag_mismatch);
        CHECK(failure.access.address==address && failure.access.mismatch_granule==address+16u*first);
        CHECK(failure.access.pointer_tag==view::extract(tagged) && failure.access.allocation_tag==0u);
        CHECK(directory.exact(24u,27u)==record && record->active && used==2u);
        CHECK(shadow.store(tagged,64u));
    }
    CHECK(!rt::try_short_private_allocation<op::release>(candidate,tagged,Address{48u},unused));
    CHECK(rt::try_short_private_allocation<op::release>(candidate,tagged,Address{64u},unused));
    CHECK(!rt::try_short_private_allocation<op::release>(candidate,tagged,Address{64u},unused));
    CHECK(directory.add_private({35u,37u,7u,9u,true,false}));
    auto const child{view::insert(35u*16u,7u)}, parent{view::insert(35u*16u,9u)};
    CHECK(shadow.store(child,48u));
    CHECK(rt::try_short_private_allocation<op::release>(candidate,child,Address{48u},unused));
    CHECK(unused==parent && shadow.check(parent,0u,48u) && !directory.exact(35u,37u));
    auto const reserved{view::insert(17u*16u,2u)};
    CHECK(!rt::try_short_private_allocation<op::release>(candidate,view::insert(17u*16u,1u),Address{64u},unused));
    CHECK(shadow.store(view::insert(18u*16u,7u),16u));
    CHECK(!rt::try_short_private_allocation<op::release>(candidate,reserved,Address{64u},unused));
    auto const rejected{rt::execute_private_allocation<op::release>(candidate,reserved,Address{64u})};
    CHECK(rejected.error==mt::operation_error::memory_access && rejected.access.mismatch_granule==18u*16u);
    CHECK(directory.exact(17u,20u) && !directory.exact(17u,20u)->active);
    CHECK(shadow.store(18u*16u,16u));
    std::fill_n(candidate.memory_begin+17u*16u,64u,std::byte{0x5a});
    CHECK(rt::try_short_private_allocation<op::release>(candidate,reserved,Address{64u},unused));
    CHECK(unused==17u*16u && shadow.check(unused,0u,64u) && !directory.exact(17u,20u));
    CHECK(std::all_of(candidate.memory_begin+unused,candidate.memory_begin+unused+64u,
                      [](std::byte b) { return b==std::byte{0x5a}; }));
    Address quick_tag{};
    for(auto const [start,size] : {std::pair{Address{63u*16u}, Address{32u}}, {Address{80u*16u}, Address{16u}}})
    {
        buffer_word(0xffffu);
        CHECK(rt::try_short_private_allocation<op::claim>(candidate,start,size,quick_tag));
        CHECK(shadow.check(quick_tag,0u,size));
        CHECK(rt::try_short_private_allocation<op::release>(candidate,quick_tag,size,unused) && unused==start);
    }
    // A tree-backed reservation requires the general path to inspect its color.
    CHECK(directory.add({23u,23u,7u,0u,false,false}));
    CHECK(!rt::try_short_private_allocation<op::claim>(candidate,address,Address{16u},unused));
    CHECK(shadow.check(address,0u,64u) && used==2u);
}

template<typename Address>
static void reservations()
{
    constexpr auto width{sizeof(Address)==4u ? mt::address_width::i32 : mt::address_width::i64};
    constexpr unsigned bits{sizeof(Address)*8u};
    constexpr auto status{sizeof(Address)==4u ? linear::mmap_memory_status_t::wasm32 : linear::mmap_memory_status_t::wasm64};
    constexpr Address base{56u*16u}, input{(Address{1} << (bits-1u)) | base};
    linear::mmap_memory_t candidate{65536u,status},reference{65536u,status};
    for(auto* owner : {&candidate,&reference})
    {
        owner->init_by_page_count(1,1);
        CHECK(owner->enable_memtag(width,false,16u,mt::owner_backend::software,bits-8u) == mt::storage_error::none);
        auto& directory{owner->memtag_shadow.allocation_directory()};
        auto const view{owner->memtag_shadow.template view<Address>(65536u)};
        CHECK(directory.add_private({50,52,2,0,false,false})); // starts before the exclusion window
        CHECK(directory.add_private({65,65,4,0,true,false})); // next page
        CHECK(view.store(view.with_tag(65u*16u,4u),16u));
        CHECK(view.store(view.with_tag(66u*16u,6u),16u));
    }
    auto const view{candidate.memtag_shadow.template view<Address>(65536u)};
    auto& directory{candidate.memtag_shadow.allocation_directory()};
    auto& used{rt::details::entropy_buffer.position};
    std::fill_n(candidate.memory_begin+base-1u,130u,std::byte{0x5a});
    for(Address length{16u}; length<=128u; length+=16u)
    {
        for(auto word : {0u,0x1234u,0xffffu})
        {
            buffer_word(static_cast<std::uint16_t>(word));
            auto const expected{rt::execute_private_allocation<op::reserve>(reference,input,length)};
            CHECK(expected);
            auto const expected_used{used};
            buffer_word(static_cast<std::uint16_t>(word));
            Address tagged{};
            auto const quick{rt::try_short_private_allocation<op::reserve>(candidate,input,length,tagged)};
            CHECK(quick == (expected_used == 2u));
            if(!quick)
            {
                CHECK(!used && !directory.exact(56u,56u+length/16u-1u) && view.check(input,0u,length));
                auto const full{rt::execute_private_allocation<op::reserve>(candidate,input,length)};
                CHECK(full);
                tagged=full.value;
            }
            auto const* item{directory.exact(56u,56u+length/16u-1u)};
            CHECK(tagged==expected.value && used==expected_used && item && !item->active);
            CHECK(view.check(input,0u,length) && !view.check(tagged,0u,length));
            Address result{};
            if(word==0xffffu)
            {
                for(Address offset{};offset<length;offset+=16u)
                {
                    CHECK(view.store(view.with_tag(base+offset,7u),16u));
                    CHECK(!rt::try_short_private_allocation<op::activate>(candidate,tagged,length,result));
                    auto const failure{rt::execute_private_allocation<op::activate>(candidate,tagged,length)};
                    CHECK(failure.error==mt::operation_error::memory_access && failure.access.error==mt::access_error::tag_mismatch);
                    CHECK(failure.access.mismatch_granule==base+offset && !item->active && used==expected_used);
                    CHECK(view.store(base+offset,16u));
                }
            }
            CHECK(rt::try_short_private_allocation<op::activate>(candidate,tagged,length,result));
            CHECK(rt::execute_private_allocation<op::activate>(reference,expected.value,length));
            auto const active{directory.locate(56u,56u+length/16u-1u)};
            CHECK(result==tagged && active && active.active() && view.check(tagged,0u,length));
            CHECK(view.load(base-16u).allocation_tag==0u && view.load(base+length).allocation_tag==0u);
            CHECK(!rt::try_short_private_allocation<op::activate>(candidate,tagged,length,result));
            CHECK(rt::try_short_private_allocation<op::release>(candidate,tagged,length,result));
            CHECK(rt::execute_private_allocation<op::release>(reference,expected.value,length));
            CHECK(result==input && view.check(input,0u,length) && !view.check(tagged,0u,length) && used==expected_used);
        }
    }
    CHECK(std::all_of(candidate.memory_begin+base-1u,candidate.memory_begin+base+129u,
                      [](std::byte b) { return b==std::byte{0x5a}; }));
    buffer_word(0u);
    rt::details::entropy_buffer.bytes.fill(0u);
    Address result{};
    CHECK(!rt::try_short_private_allocation<op::reserve>(candidate,input,Address{16u},result) && used==0u);
    auto const exhausted{rt::execute_private_allocation<op::reserve>(candidate,input,Address{16u})};
    CHECK(exhausted.error==mt::operation_error::allocation_entropy && used==32u && !directory.exact(56u,56u));
}
template<typename Address>
static void spare_with_tree_neighbors()
{
    constexpr auto width{sizeof(Address)==4u ? mt::address_width::i32 : mt::address_width::i64};
    constexpr auto status{sizeof(Address)==4u ? linear::mmap_memory_status_t::wasm32 : linear::mmap_memory_status_t::wasm64};
    constexpr Address base{65u*16u}, length{32u};
    linear::mmap_memory_t candidate{65536u,status},reference{65536u,status};
    for(auto* owner : {&candidate,&reference})
    {
        owner->init_by_page_count(1,1);
        CHECK(owner->enable_memtag(width,false,4u,mt::owner_backend::software)==mt::storage_error::none);
        auto& dir{owner->memtag_shadow.allocation_directory()};
        CHECK(dir.add_private({62u,62u,15u,0u,false,false}));
        CHECK(dir.add_private({130u,130u,8u,0u,false,false}));
        CHECK(dir.add_private({200u,201u,7u,0u,false,false}));
        dir.remove(dir.locate(200u,201u));
        CHECK(dir.add_permanent(63u,63u,2u));
        CHECK(dir.add_permanent(70u,70u,4u));
        auto view{owner->memtag_shadow.template view<Address>(65536u)};
        CHECK(view.store(view.with_tag(63u*16u,2u),16u));
        CHECK(view.store(view.with_tag(68u*16u,9u),16u));
        CHECK(view.store(view.with_tag(70u*16u,4u),16u));
    }
    auto& dir{candidate.memtag_shadow.allocation_directory()};
    auto view{candidate.memtag_shadow.template view<Address>(65536u)};
    auto& used{rt::details::entropy_buffer.position};
    Address tagged{};
    buffer_word(0xffffu);
    CHECK(!rt::try_short_private_allocation<op::reserve>(candidate,Address{69u*16u},length,tagged));
    CHECK(!rt::try_short_private_allocation<op::reserve>(candidate,Address{130u*16u},length,tagged));
    CHECK(!used); // An active tag and a pending reservation both reject an overlap before drawing entropy.
    buffer_word(0u);
    CHECK(!rt::try_short_private_allocation<op::reserve>(candidate,base,length,tagged));
    CHECK(!used && !dir.exact(65,66));
    for(unsigned rank{1u}; rank<=16u; ++rank)
    {
        auto const word{static_cast<std::uint16_t>(rank*4095u)};
        buffer_word(word);
        auto expected{rt::execute_private_allocation<op::reserve>(reference,base,length)};
        CHECK(expected && used==2u);
        buffer_word(word);
        if(!rt::try_short_private_allocation<op::reserve>(candidate,base,length,tagged))
        {
            // A tree neighbor may require the ordinary owner transition.
            // Its observable color, entropy consumption and extent must match.
            auto const actual{rt::execute_private_allocation<op::reserve>(candidate,base,length)};
            CHECK(actual);
            tagged=actual.value;
        }
        auto const color{view.pointer_tag(tagged)};
        CHECK(tagged==expected.value && used==2u && color && color!=15u && color!=2u && color!=4u && color!=9u);
        unsigned count{};
        dir.visit(0u,UINT64_MAX,[&](mt::allocation_extent const& e) noexcept {
            constexpr unsigned order[]{62,63,65,70,130};
            CHECK(count<5 && e.first==order[count++]);
        });
        CHECK(count==5 && dir.exact(65,66) && !dir.exact(65,66)->active);
        Address result{};
        CHECK(rt::try_short_private_allocation<op::activate>(candidate,tagged,length,result) && result==tagged);
        CHECK(rt::try_short_private_allocation<op::release>(candidate,tagged,length,result) && result==base);
        CHECK(rt::execute_private_allocation<op::release>(reference,tagged,length));
    }
}

// The fast prefix and live-length paths both preserve the raw shadow,
// unused ADM bits, the exact lifetime and every zeroed byte.
static void adm16_committed_prefix()
{
    using address_type=std::uint64_t;
    constexpr address_type base{24u*16u}, metadata{UINT64_C(0x057a000000000000)}, pointer{metadata|base};
    constexpr std::size_t length{64u}, end{base+length}, window_end{end+5u*16u};
    linear::mmap_memory_t memory{65536u,linear::mmap_memory_status_t::wasm64};
    memory.init_by_page_count(1,2);
    CHECK(memory.enable_memtag(mt::address_width::i64,false,16u,mt::owner_backend::software)==mt::storage_error::none);
    auto& directory{memory.memtag_shadow.allocation_directory()};
    auto const shadow{memory.memtag_shadow.view<address_type>(65536u)};
    CHECK(directory.add_private({19u,20u,2u,0u,false,false})); // issued color with zero backing
    CHECK(shadow.store(shadow.with_tag(end,4u),16u));         // raw color beyond the allocation
    std::fill_n(memory.memory_begin+base-1u,length+2u,std::byte{0x5a});
    auto& used{rt::details::entropy_buffer.position};
    buffer_word(0xffffu);
    address_type value{};
    CHECK(!rt::try_short_adm16_private_allocation<op::claimz>(memory,metadata+65520u,length,window_end,value));
    CHECK(!rt::try_short_adm16_private_allocation<op::claimz>(memory,pointer+1u,length,window_end,value));
    CHECK(!rt::try_short_adm16_private_allocation<op::claimz>(memory,pointer,UINT64_MAX,window_end,value));
    CHECK(!used && !directory.exact(base/16u,end/16u-1u) && memory.memory_begin[base]==std::byte{0x5a});
    // The five-granule radius must be backed on both sides. A full
    // diagnostic transition can handle clipped neighbors after a quick miss.
    constexpr address_type radius{mt::allocation_details::reach*mt::granule_size};
    constexpr address_type upper{65536u-radius-length};
    for(address_type edge : {radius-mt::granule_size,upper+mt::granule_size})
    {
        CHECK(!rt::try_short_adm16_private_allocation<op::claim>(memory,metadata|edge,length,65536u,value));
        CHECK(!used && !directory.exact(edge/16u,(edge+length)/16u-1u));
    }
    CHECK(directory.add_private({upper/16u-1u,upper/16u-1u,3u,0u,false,false}));
    for(address_type edge : {radius,upper})
    {
        buffer_word(0xffffu);
        CHECK(rt::try_short_adm16_private_allocation<op::claim>(memory,metadata|edge,length,65536u,value));
        address_type raw{};
        CHECK(rt::try_short_adm16_private_allocation<op::release>(memory,value,length,65536u,raw));
        CHECK(raw==(metadata|edge) && used==2u);
    }
    buffer_word(0xffffu);
    CHECK(rt::try_short_adm16_private_allocation<op::claimz>(memory,pointer,length,window_end-1u,value));
    auto const tag{shadow.pointer_tag(value)};
    CHECK(tag && tag!=2u && tag!=4u && shadow.clear_tag(value)==pointer && used==2u);
    CHECK(std::all_of(memory.memory_begin+base,memory.memory_begin+end,[](std::byte byte){ return byte==std::byte{}; }));
    CHECK(memory.memory_begin[base-1u]==std::byte{0x5a} && memory.memory_begin[end]==std::byte{0x5a});
    for(address_type offset{};offset<length;offset+=16u) { CHECK(shadow.load(base+offset).allocation_tag==tag); }
    address_type result{};
    CHECK(!rt::try_short_adm16_private_allocation<op::release>(memory,pointer,length,end,result));
    CHECK(shadow.store(base+32u,16u));
    CHECK(!rt::try_short_adm16_private_allocation<op::release>(memory,value,length,end,result));
    CHECK(directory.exact(base/16u,end/16u-1u)->active && shadow.load(base).allocation_tag==tag);
    CHECK(shadow.store(value+32u,16u));
    CHECK(rt::try_short_adm16_private_allocation<op::release>(memory,value,length,end-1u,result));
    CHECK(result==pointer && !directory.exact(base/16u,end/16u-1u) && shadow.load(end).allocation_tag==4u);
    CHECK(rt::try_short_adm16_private_allocation<op::reserve>(memory,pointer,length,window_end,value));
    CHECK(!directory.exact(base/16u,end/16u-1u)->active && shadow.load(base).allocation_tag==0u);
    CHECK(rt::try_short_adm16_private_allocation<op::activate>(memory,value,length,end,result) && result==value);
    CHECK(rt::try_short_adm16_private_allocation<op::release>(memory,value,length,end,result) && result==pointer);

    // Use a different directory index slot so this case takes the short path.
    constexpr address_type grown{65536u+1024u+base}, grown_pointer{metadata|grown};
    CHECK(!rt::try_short_adm16_private_allocation<op::claim>(memory,grown_pointer,length,65536u,value));
    CHECK(memory.grow_strictly(1));
    CHECK(directory.add_private({grown/16u-3u,grown/16u-3u,3u,0u,false,false}));
    CHECK(rt::try_short_adm16_private_allocation<op::claim>(memory,grown_pointer,length,65536u,value));
    CHECK(shadow.clear_tag(value)==grown_pointer && shadow.pointer_tag(value)!=3u);
    CHECK(rt::try_short_adm16_private_allocation<op::release>(memory,value,length,65536u,result) && result==grown_pointer);
}

static void indexed_collisions()
{
    mt::managed_allocations directory;
    constexpr std::uint64_t first{24u}, stride{64u*2048u};
    constexpr unsigned bucket_capacity{16u};
    for(unsigned i{}; i <= bucket_capacity; ++i)
    {
        auto const start{first+i*stride};
        CHECK(directory.add_private({start,start,6u,0u,true,false}));
        CHECK(static_cast<bool>(directory.locate_indexed(start,start)) == (i < bucket_capacity));
        CHECK(directory.exact(start,start));
    }
    auto const removed{first+stride};
    directory.remove(directory.locate(removed,removed));
    CHECK(!directory.exact(removed,removed));
    auto const replacement{first+(bucket_capacity+1u)*stride};
    CHECK(directory.add_private({replacement,replacement,7u,0u,true,false}));
    CHECK(directory.exact(replacement,replacement));
    unsigned next{};
    directory.visit(first,replacement,[&](mt::allocation_extent const& value) noexcept
    {
        if(next == 1u) { ++next; }
        CHECK(next <= bucket_capacity+1u && value.first == first+next++*stride);
    });
    CHECK(next==bucket_capacity+2u);

    // Neither a distant permanent allocation nor the fallback extent at the
    // far end of the tree intersects the indexed allocation's neighborhood.
    CHECK(directory.add_permanent(2u,3u,4u));
    CHECK(directory.add_private({first-3u,first-1u,5u,0u,false,false}));
    unsigned covered{};
    CHECK(directory.visit_indexed_window<5u>(first+4u,first+4u,[&](mt::allocation_extent const& value) noexcept
    {
        CHECK(value.first == (covered++ == 0u ? first-3u : first));
    }));
    CHECK(covered==2u);
    auto const check_colors=[&](std::uint8_t first_color) noexcept
    {
        CHECK(directory.visit_indexed_colors<5u>(first+4u,first+4u,[&](auto left,auto right) noexcept
        {
            // Active allocation colors are supplied by the caller from shadow memory.
            CHECK(left[0]==first_color && left[1]==0u && left[2]==0u && left[3]==0u && left[4]==0u);
            CHECK(std::all_of(right.begin(),right.end(),[](auto color) noexcept { return color==0u; }));
        }, [](std::uint8_t) noexcept { CHECK(false); }));
    };
    check_colors(5u);
    directory.remove(directory.locate(first-3u,first-1u));
    CHECK(directory.add_private({first-3u,first-3u,5u,0u,false,false}));
    check_colors(0u);
    unsigned neighbors{};
    CHECK(directory.visit_indexed_window<5u>(first+4u,first+4u,[&](mt::allocation_extent const& value) noexcept
    {
        CHECK(value.first == first);
        ++neighbors;
    }));
    CHECK(neighbors==1u);

    mt::managed_allocations restored;
    restored.take(directory);
    auto ignore=[](mt::allocation_extent const&) noexcept {};
    CHECK(restored.visit_indexed_window<5u>(first+4u,first+4u,ignore));
    CHECK(restored.add_permanent(first+8u,first+8u,5u));
    CHECK(!restored.visit_indexed_window<5u>(first+4u,first+4u,ignore));
    CHECK(restored.remove_permanent(first+8u,first+8u,5u));
    CHECK(restored.visit_indexed_window<5u>(first+4u,first+4u,ignore));
}

static void indexed_growing_heap()
{
    mt::managed_allocations directory;
    constexpr std::uint64_t count{384u}, step{64u}, offset{10u};
    auto const insert=[&](std::uint64_t page) noexcept
    {
        auto const first{page*step+offset};
        CHECK(directory.add_private({first,first+1u,7u,0u,true,false}));
        CHECK(directory.locate_indexed(first,first+1u));
    };

    // Alternating halves inserts after the recent page in one step and
    // before it in the next. A growing heap must still read back in order.
    for(std::uint64_t i{}; i < count/2u; ++i)
    {
        insert(count/2u+i);
        insert(i);
    }
    auto const first_removed{(count/2u)*step+offset};
    directory.remove(directory.locate(first_removed,first_removed+1u));
    CHECK(!directory.exact(first_removed,first_removed+1u));
    insert(count/2u); // Reuse the empty page between two live neighbors.

    std::uint64_t visited{};
    directory.visit(offset,count*step,[&](mt::allocation_extent const& item) noexcept
    {
        CHECK(item.first == visited*step+offset && item.last == item.first+1u && item.tag == 7u);
        ++visited;
    });
    CHECK(visited==count);
}

#endif

int main()
{
#if defined(__linux__)
    indexed_collisions();
    indexed_growing_heap();
    adm16_committed_prefix();
    spare_with_tree_neighbors<std::uint32_t>();
    spare_with_tree_neighbors<std::uint64_t>();
    cases<std::uint32_t>();
    cases<std::uint64_t>();
    reservations<std::uint32_t>();
    reservations<std::uint64_t>();
#endif
}
#include <uwvm2/utils/macro/pop_macros.h>
