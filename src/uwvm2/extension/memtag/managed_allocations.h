// A backing-memory-owned directory of nonoverlapping managed extents, protected
// by that owner's tag lease. Its nodes and index pages use the memtag resource pool.
#pragma once
#include <uwvm2/utils/allocator/resource_limit.h>
#ifndef UWVM_MODULE
# include <algorithm>
# include <atomic>
# include <bit>
# include <cstddef>
# include <cstdint>
# include <new>
# include <span>
# include <utility>
# include "instruction.h"
#endif
#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif
UWVM_MODULE_EXPORT namespace uwvm2::extension::memtag
{
    class managed_allocations
    {
    public:
        using extent = allocation_extent;
    private:
        struct node
        {
            extent value{};
            node* child[2]{};
            unsigned height{1};
        };
        node* root_{};
        ::std::uint64_t tree_first_{UINT64_MAX}, tree_last_{};
        ::std::uint64_t tree_gap_first_{UINT64_MAX}, tree_gap_last_{};

        // Short private/shared lifetimes frequently reuse a set of address pages.
        // A set bit identifies the sole extent beginning at that granule. Extents up
        // to max_indexed_span (32 granules = 512 bytes) live in page(first/64) even
        // when crossing into page(first/64 + 1); spill_starts records the unique
        // cross-page extent (disjointness guarantees at most one per page).
        static constexpr unsigned page_granules{64}, max_indexed_span{64}, page_slots{2048},
                                  page_bucket_limit{16}, max_spare_pages{64}, max_warm_empty_pages{64},
                                  max_spare_nodes{64};
    public:
        static constexpr unsigned indexed_granule_limit{max_indexed_span};
    private:
        // Compact 4-byte indexed extent slot (max_indexed_span <= 64):
        //   bits  0..7 : span_minus_1 (last - first, 0..63)
        //   bits  8..15: tag (0..15)
        //   bits 16..23: parent (0..15)
        //   bits 24..31: flags (bit 0 = active, bit 1 = permanent)
        static constexpr ::std::uint32_t pack_slot(unsigned span_minus_1, ::std::uint8_t tag,
                                                   ::std::uint8_t parent, bool active, bool permanent) noexcept
        {
            return static_cast<::std::uint32_t>(span_minus_1 & 0xffu) |
                   (static_cast<::std::uint32_t>(tag) << 8u) |
                   (static_cast<::std::uint32_t>(parent) << 16u) |
                   (active ? (UINT32_C(1) << 24u) : 0u) |
                   (permanent ? (UINT32_C(1) << 25u) : 0u);
        }
        static constexpr extent unpack_slot(::std::uint64_t page_number, unsigned bit, ::std::uint32_t word) noexcept
        {
            auto const first{page_number * page_granules + bit};
            return {first, first + (word & 0xffu),
                    static_cast<::std::uint8_t>((word >> 8u) & 0xffu),
                    static_cast<::std::uint8_t>((word >> 16u) & 0xffu),
                    ((word >> 24u) & 1u) != 0u,
                    ((word >> 25u) & 1u) != 0u};
        }
        union compact_slot
        {
            ::std::uint32_t value;
            // The starts bitmap publishes a slot only after writing its word.
            // Fresh or recycled pages need no writes to the other 63 slots.
            compact_slot() noexcept {}
        };
        struct index;
        struct page
        {
            ::std::uint64_t number{}, starts{}, range_starts{}, spill_starts{}, reserved_starts{};
            page* prev{};
            page* next{};
            page* bucket_next{};
            index* table{};
            compact_slot slots[page_granules];
            // Placed at the tail so pages with no reserve() extents never fault
            // these cold cache lines into L1. The 8-byte zero pad before
            // reserved_colors lets 5-granule left-edge windows read in-bounds
            // when page(number - 1) has no reservations.
            ::std::uint8_t reserved_colors_pad_[8]{};
            ::std::uint8_t reserved_colors[page_granules + max_indexed_span]{};
        };
        struct index
        {
            page* slots[page_slots]{};
            page* first{}; // occupied and warm-empty pages in O(1) unsorted doubly-linked list
            page* spare{}; // free-list of up to max_spare_pages empty pages (linked via next)
            unsigned spare_count{};
            unsigned nonempty_pages{};
            unsigned warm_empty_pages{};
            ::std::uint32_t spill_reserved_buckets[64]{};
            ::std::uint32_t reserved_page_buckets[64]{};
        };
        page* recent_page_{}; // the sole page until a second page needs an index
        page* recent_page2_{}; // 4-way MRU page cache slots (e.g. stack + heap bins)
        page* recent_page3_{};
        page* recent_page4_{};
        index* spare_table_{}; // cached empty index table (may also hold spare pages)
        node* spare_nodes_{}; // recycled AVL nodes for >64-granule extents
        unsigned spare_node_count_{};
        ::std::size_t reserved_count_{}; // count of inactive reserve() extents across pages & tree
        ::std::size_t spill_count_{}; // count of cross-page indexed extents across pages
        ::std::size_t tree_reserved_count_{}; // count of inactive reserve() extents stored in AVL tree
        ::std::size_t spill_reserved_count_{}; // count of inactive cross-page indexed reserve() extents
        ::std::uint64_t spill_reserved_mask_{}; // bit (p+1)&63 set iff some page with (p+1)&63 has an inactive spill
        ::std::uint64_t reserved_pages_mask_{}; // bit p&63 set iff some page with p&63 has reserved_starts != 0
        mutable extent exact_scratch_{}; // materializes indexed extent only for cold exact() queries

        [[gnu::always_inline]] void note_spill_reserved_add(page const* entry) noexcept
        {
            ++spill_reserved_count_;
            auto const bucket{static_cast<unsigned>((entry->number + 1u) & 63u)};
            if(auto* const t = entry->table)
            {
                if(++t->spill_reserved_buckets[bucket] == 1u) { spill_reserved_mask_ |= (UINT64_C(1) << bucket); }
            }
            else { spill_reserved_mask_ |= (UINT64_C(1) << bucket); }
        }
        [[gnu::always_inline]] void note_spill_reserved_remove(page const* entry) noexcept
        {
            --spill_reserved_count_;
            auto const bucket{static_cast<unsigned>((entry->number + 1u) & 63u)};
            if(auto* const t = entry->table)
            {
                if(--t->spill_reserved_buckets[bucket] == 0u) { spill_reserved_mask_ &= ~(UINT64_C(1) << bucket); }
            }
            else { spill_reserved_mask_ = 0u; }
        }
        [[gnu::always_inline]] void note_page_reserved_became_nonzero(page const* entry) noexcept
        {
            auto const bucket{static_cast<unsigned>(entry->number & 63u)};
            if(auto* const t = entry->table)
            {
                if(++t->reserved_page_buckets[bucket] == 1u) { reserved_pages_mask_ |= (UINT64_C(1) << bucket); }
            }
            else { reserved_pages_mask_ = UINT64_C(1) << bucket; }
        }
        [[gnu::always_inline]] void note_page_reserved_became_zero(page const* entry) noexcept
        {
            auto const bucket{static_cast<unsigned>(entry->number & 63u)};
            if(auto* const t = entry->table)
            {
                if(--t->reserved_page_buckets[bucket] == 0u) { reserved_pages_mask_ &= ~(UINT64_C(1) << bucket); }
            }
            else { reserved_pages_mask_ = 0u; }
        }
        [[gnu::always_inline]] void mark_page_reserved_bit(page* entry, ::std::uint64_t mask) noexcept
        {
            auto const prev{entry->reserved_starts};
            entry->reserved_starts = prev | mask;
            if(prev == 0u) [[unlikely]] { note_page_reserved_became_nonzero(entry); }
        }
        [[gnu::always_inline]] void clear_page_reserved_bit(page* entry, ::std::uint64_t mask) noexcept
        {
            auto const next{entry->reserved_starts & ~mask};
            entry->reserved_starts = next;
            if(next == 0u) [[unlikely]] { note_page_reserved_became_zero(entry); }
        }
        [[nodiscard,gnu::always_inline]] bool has_spill_reserved_for(::std::uint64_t number) const noexcept
        { return ((spill_reserved_mask_ >> (number & 63u)) & 1u) != 0u; }
        [[nodiscard,gnu::always_inline]] bool page_bucket_has_reserved(::std::uint64_t number) const noexcept
        { return ((reserved_pages_mask_ >> (number & 63u)) & 1u) != 0u; }

        template<typename T>
        static T* allocate() noexcept
        {
            namespace alloc=::uwvm2::utils::allocator::resource;
            auto* bytes{alloc::try_bytes<alloc::pool::memtag>(sizeof(T))};
            return bytes ? ::new(static_cast<void*>(bytes)) T{} : nullptr;
        }
        template<typename T>
        static void destroy(T* item) noexcept
        {
            item->~T();
            namespace alloc=::uwvm2::utils::allocator::resource;
            alloc::free_bytes<alloc::pool::memtag>(reinterpret_cast<::std::byte*>(item));
        }
        static page* pop_spare(index* table) noexcept
        {
            auto* item{table->spare};
            if(!item) { return nullptr; }
            table->spare=item->next;
            --table->spare_count;
            item->prev=nullptr;
            item->next=nullptr;
            item->bucket_next=nullptr;
            return item;
        }
        static void push_spare(index* table, page* item) noexcept
        {
            if(table->spare_count < max_spare_pages)
            {
                item->prev=nullptr;
                item->bucket_next=nullptr;
                item->next=table->spare;
                table->spare=item;
                ++table->spare_count;
            }
            else { destroy(item); }
        }
        static void drain_spares(index* table) noexcept
        {
            while(auto* item=table->spare) { table->spare=item->next; destroy(item); }
            table->spare_count=0u;
        }
        [[nodiscard,gnu::always_inline]] node* pop_spare_node() noexcept
        {
            auto* const item{spare_nodes_};
            if(!item) { return nullptr; }
            spare_nodes_ = item->child[0];
            --spare_node_count_;
            item->child[0] = nullptr;
            item->child[1] = nullptr;
            item->height = 1u;
            return item;
        }
        [[gnu::always_inline]] void push_spare_node(node* item) noexcept
        {
            if(spare_node_count_ < max_spare_nodes)
            {
                item->child[0] = spare_nodes_;
                spare_nodes_ = item;
                ++spare_node_count_;
            }
            else { destroy(item); }
        }
        void drain_spare_nodes() noexcept
        {
            while(auto* item = spare_nodes_) { spare_nodes_ = item->child[0]; destroy(item); }
            spare_node_count_ = 0u;
        }
        [[gnu::always_inline]] void invalidate_recent_page(page* item, page* fallback) noexcept
        {
            if(item == recent_page4_) { recent_page4_ = nullptr; }
            else if(item == recent_page3_) { recent_page3_ = ::std::exchange(recent_page4_, nullptr); }
            else if(item == recent_page2_)
            {
                recent_page2_ = ::std::exchange(recent_page3_, ::std::exchange(recent_page4_, nullptr));
            }
            else if(item == recent_page_)
            {
                recent_page_ = recent_page2_
                    ? ::std::exchange(recent_page2_, ::std::exchange(recent_page3_, ::std::exchange(recent_page4_, nullptr)))
                    : fallback;
            }
        }
        void drain_warm_empty_pages(index* table) noexcept
        {
            if(!table || !table->warm_empty_pages) { return; }
            for(auto* item = table->first; item; )
            {
                auto* const next_item{item->next};
                if(!item->starts)
                {
                    auto** bucket{&table->slots[slot(item->number)]};
                    while(*bucket != item) { bucket = &(*bucket)->bucket_next; }
                    *bucket = item->bucket_next;
                    if(item->prev) { item->prev->next = item->next; }
                    else { table->first = item->next; }
                    if(item->next) { item->next->prev = item->prev; }
                    invalidate_recent_page(item, table->first);
                    --table->warm_empty_pages;
                    destroy(item);
                }
                item = next_item;
            }
            if(!table->first)
            {
                recent_page_ = nullptr;
                recent_page2_ = nullptr;
                recent_page3_ = nullptr;
                recent_page4_ = nullptr;
                if(!spare_table_) { spare_table_ = table; }
                else
                {
                    drain_spares(table);
                    destroy(table);
                }
            }
        }
        static constexpr unsigned slot(::std::uint64_t number) noexcept
        { return static_cast<unsigned>(number & (page_slots - 1u)); }
        [[nodiscard,gnu::always_inline]] page* lookup_page(::std::uint64_t number) const noexcept
        {
            auto* entry{recent_page_};
            if(!entry || entry->number == number) [[likely]] { return entry; }
            if(auto* p2 = recent_page2_; p2 && p2->number == number) [[likely]] { return p2; }
            if(auto* p3 = recent_page3_; p3 && p3->number == number) [[likely]] { return p3; }
            if(auto* p4 = recent_page4_; p4 && p4->number == number) [[likely]] { return p4; }
            if(!entry->table) { return nullptr; }
            for(entry=entry->table->slots[slot(number)]; entry; entry=entry->bucket_next)
            {
                if(entry->number == number) { return entry; }
            }
            return nullptr;
        }
        [[gnu::always_inline]] void touch_recent(page* entry) noexcept
        {
            if(entry == recent_page_) { return; }
            if(entry == recent_page2_)
            {
                recent_page2_ = recent_page_;
                recent_page_ = entry;
                return;
            }
            if(entry == recent_page3_)
            {
                recent_page3_ = recent_page2_;
                recent_page2_ = recent_page_;
                recent_page_ = entry;
                return;
            }
            recent_page4_ = recent_page3_;
            recent_page3_ = recent_page2_;
            recent_page2_ = recent_page_;
            recent_page_ = entry;
        }
        [[nodiscard,gnu::always_inline]] page* lookup_page_touch(::std::uint64_t number) noexcept
        {
            auto* entry{recent_page_};
            if(!entry || entry->number == number) [[likely]] { return entry; }
            if(auto* p2 = recent_page2_; p2 && p2->number == number) [[likely]]
            {
                recent_page2_ = entry;
                recent_page_ = p2;
                return p2;
            }
            if(auto* p3 = recent_page3_; p3 && p3->number == number) [[likely]]
            {
                recent_page3_ = recent_page2_;
                recent_page2_ = entry;
                recent_page_ = p3;
                return p3;
            }
            if(auto* p4 = recent_page4_; p4 && p4->number == number) [[likely]]
            {
                recent_page4_ = recent_page3_;
                recent_page3_ = recent_page2_;
                recent_page2_ = entry;
                recent_page_ = p4;
                return p4;
            }
            if(!entry->table) { return nullptr; }
            for(entry = entry->table->slots[slot(number)]; entry; entry = entry->bucket_next)
            {
                if(entry->number == number)
                {
                    recent_page4_ = recent_page3_;
                    recent_page3_ = recent_page2_;
                    recent_page2_ = recent_page_;
                    recent_page_ = entry;
                    return entry;
                }
            }
            return nullptr;
        }
        // The caller looked up this page under the same lease. The first page
        // needs only the owner pointer. Allocate a hash index on the second.
        [[nodiscard,gnu::noinline]] page* open_page(::std::uint64_t number) noexcept
        {
            if(!recent_page_)
            {
                if(spare_table_ && spare_table_->spare)
                {
                    auto* first{pop_spare(spare_table_)};
                    first->number=number;
                    first->table=nullptr;
                    return first;
                }
                auto* first{allocate<page>()};
                if(!first && (spare_table_ || spare_nodes_))
                {
                    if(spare_table_)
                    {
                        drain_spares(spare_table_);
                        destroy(::std::exchange(spare_table_,nullptr));
                    }
                    drain_spare_nodes();
                    first=allocate<page>();
                }
                if(first) { first->number=number; }
                return first;
            }
            if(!recent_page_->table && !recent_page_->starts)
            {
                recent_page_->number=number;
                return recent_page_;
            }
            auto* table{recent_page_->table};
            page* fresh{};
            if(!table)
            {
                auto const occupied{slot(recent_page_->number)};
                if(spare_table_)
                {
                    table=::std::exchange(spare_table_,nullptr);
                    fresh=table->spare ? pop_spare(table) : allocate<page>();
                }
                else
                {
                    table=allocate<index>();
                    if(!table && spare_nodes_) { drain_spare_nodes(); table=allocate<index>(); }
                    if(!table) { return nullptr; }
                    fresh=allocate<page>();
                }
                if(!fresh && spare_nodes_)
                {
                    drain_spare_nodes();
                    fresh=allocate<page>();
                }
                if(!fresh)
                {
                    if(!spare_table_) { spare_table_=table; }
                    else { drain_spares(table); destroy(table); }
                    return nullptr;
                }
                recent_page_->prev=nullptr;
                recent_page_->next=nullptr;
                recent_page_->bucket_next=nullptr;
                table->slots[occupied]=table->first=recent_page_;
                table->nonempty_pages = recent_page_->starts ? 1u : 0u;
                table->warm_empty_pages = recent_page_->starts ? 0u : 1u;
                recent_page_->table=table;
                if(recent_page_->reserved_starts != 0u)
                {
                    table->reserved_page_buckets[static_cast<unsigned>(recent_page_->number & 63u)] = 1u;
                    if(spill_reserved_count_ != 0u)
                    { table->spill_reserved_buckets[static_cast<unsigned>((recent_page_->number + 1u) & 63u)] = 1u; }
                }
            }
            else
            {
                unsigned depth{};
                for(auto* item=table->slots[slot(number)]; item; item=item->bucket_next)
                {
                    if(++depth == page_bucket_limit) { return nullptr; }
                }
                fresh=table->spare ? pop_spare(table) : allocate<page>();
                if(!fresh && table->warm_empty_pages)
                {
                    for(auto* item=table->first; item; item=item->next)
                    {
                        if(!item->starts)
                        {
                            auto** b{&table->slots[slot(item->number)]};
                            while(*b != item) { b=&(*b)->bucket_next; }
                            *b=item->bucket_next;
                            if(item->prev) { item->prev->next=item->next; }
                            else { table->first=item->next; }
                            if(item->next) { item->next->prev=item->prev; }
                            invalidate_recent_page(item, table->first);
                            --table->warm_empty_pages;
                            item->prev=nullptr; item->next=nullptr; item->bucket_next=nullptr;
                            fresh=item;
                            break;
                        }
                    }
                }
                if(!fresh && (spare_table_ || spare_nodes_))
                {
                    if(spare_table_)
                    {
                        drain_spares(spare_table_);
                        destroy(::std::exchange(spare_table_,nullptr));
                    }
                    drain_spare_nodes();
                    fresh=allocate<page>();
                }
                if(!fresh) { return nullptr; }
            }
            fresh->number=number;
            fresh->table=table;
            fresh->prev=nullptr;
            fresh->next=table->first;
            if(table->first) { table->first->prev=fresh; }
            table->first=fresh;
            auto& bucket{table->slots[slot(number)]};
            fresh->bucket_next=bucket;
            bucket=fresh;
            ++table->warm_empty_pages;
            return fresh;
        }
        [[gnu::noinline,gnu::cold]] void close_page(page* entry) noexcept
        {
            auto* table{entry->table};
            if(!table)
            {
                // Keep the sole empty page warm to avoid allocate/destroy
                // thrashing across every top-level stack frame claim/release.
                return;
            }
            if(table->warm_empty_pages) { --table->warm_empty_pages; }
            auto** bucket{&table->slots[slot(entry->number)]};
            while(*bucket != entry) { bucket=&(*bucket)->bucket_next; }
            *bucket=entry->bucket_next;
            if(entry->prev) { entry->prev->next=entry->next; }
            else { table->first=entry->next; }
            if(entry->next) { entry->next->prev=entry->prev; }
            invalidate_recent_page(entry, table->first);
            entry->prev=nullptr;
            entry->next=nullptr;
            entry->bucket_next=nullptr;
            if(table->first)
            {
                push_spare(table,entry);
            }
            else
            {
                // Retain the emptied page as the warm recent_page_ and cache
                // the empty index table (and its spare pages).
                entry->table=nullptr;
                recent_page_=entry;
                recent_page2_=nullptr;
                recent_page3_=nullptr;
                recent_page4_=nullptr;
                if(!spare_table_) { spare_table_=table; }
                else
                {
                    drain_spares(table);
                    destroy(table);
                }
            }
        }
        [[gnu::always_inline]] void on_page_became_empty(page* entry) noexcept
        {
            if(auto* const table{entry->table})
            {
                --table->nonempty_pages;
                ++table->warm_empty_pages;
                if(table->warm_empty_pages > max_warm_empty_pages) [[unlikely]]
                {
                    close_page(entry);
                    return;
                }
            }
            touch_recent(entry);
        }
        void clear_pages() noexcept
        {
            if(recent_page_)
            {
                if(auto* table=recent_page_->table)
                {
                    while(auto* entry=table->first) { table->first=entry->next; destroy(entry); }
                    drain_spares(table);
                    destroy(table);
                }
                else { destroy(recent_page_); }
                recent_page_=nullptr;
            }
            recent_page2_=nullptr;
            recent_page3_=nullptr;
            recent_page4_=nullptr;
            if(spare_table_)
            {
                drain_spares(spare_table_);
                destroy(spare_table_);
                spare_table_=nullptr;
            }
        }
        // Only a multiple-granule extent can start before the window and
        // still intersect it. Select its nearest possible start without
        // loading a record for an unrelated single-granule allocation.
        [[gnu::always_inline]] static ::std::uint64_t starts_in_page(page const& entry,
                                                                    unsigned start, unsigned end) noexcept
        {
            auto const before{(::std::uint64_t{1} << start)-1u};
            auto const through{UINT64_MAX >> (page_granules-1u-end)};
            auto starts{entry.starts & through & ~before};
            if(auto prior=entry.range_starts & before) [[unlikely]]
            {
                auto const bit{static_cast<unsigned>(::std::bit_width(prior)-1u)};
                if(bit + (entry.slots[bit].value & 0xffu) >= start) { starts |= ::std::uint64_t{1} << bit; }
            }
            return starts;
        }
        static ::std::uint64_t starts_in(page const& entry, ::std::uint64_t first, ::std::uint64_t last) noexcept
        {
            auto const lo_page{first / page_granules};
            if(entry.number < lo_page)
            {
                if(entry.number + 1u == lo_page && entry.spill_starts)
                {
                    auto const bit{static_cast<unsigned>(::std::countr_zero(entry.spill_starts))};
                    auto const span_m1{entry.slots[bit].value & 0xffu};
                    if(bit + span_m1 >= page_granules + static_cast<unsigned>(first % page_granules))
                    { return entry.spill_starts; }
                }
                return 0u;
            }
            auto const start=entry.number == lo_page ? static_cast<unsigned>(first % page_granules) : 0u;
            auto const end=entry.number == last/page_granules ? static_cast<unsigned>(last % page_granules) : page_granules-1u;
            return starts_in_page(entry,start,end);
        }
        static unsigned height(node const* item) noexcept { return item == nullptr ? 0u : item->height; }
        static void update(node* item) noexcept
        {
            auto a{height(item->child[0])}, b{height(item->child[1])};
            item->height = 1u + (a < b ? b : a);
        }
        static node* rotate(node* root, unsigned side) noexcept
        {
            node* top{root->child[side]};
            root->child[side] = top->child[1u-side];
            top->child[1u-side] = root;
            update(root); update(top);
            return top;
        }
        static node* balance(node* item) noexcept
        {
            update(item);
            auto a{height(item->child[0])}, b{height(item->child[1])};
            if(a <= b+1u && b <= a+1u) { return item; }
            unsigned side{static_cast<unsigned>(a < b)};
            node* heavy{item->child[side]};
            if(height(heavy->child[side]) < height(heavy->child[1u-side]))
            { item->child[side] = rotate(heavy,1u-side); }
            return rotate(item,side);
        }
        static node* insert(node* tree, node* item) noexcept
        {
            if(!tree) { return item; }
            unsigned side{static_cast<unsigned>(item->value.first > tree->value.first)};
            tree->child[side] = insert(tree->child[side],item);
            return balance(tree);
        }
        static node* detach_first(node* tree, node*& first) noexcept
        {
            if(!tree->child[0]) { first=tree; return tree->child[1]; }
            tree->child[0] = detach_first(tree->child[0],first);
            return balance(tree);
        }
        node* erase(node* tree, ::std::uint64_t first) noexcept
        {
            if(first != tree->value.first)
            {
                unsigned side{static_cast<unsigned>(first > tree->value.first)};
                tree->child[side] = erase(tree->child[side],first);
                return balance(tree);
            }
            node* left{tree->child[0]}, *right{tree->child[1]};
            push_spare_node(tree);
            if(!right) { return left; }
            node* next{};
            right=detach_first(right,next);
            next->child[0]=left;
            next->child[1]=right;
            return balance(next);
        }
        static void clear(node* item) noexcept
        {
            if(!item) { return; }
            clear(item->child[0]); clear(item->child[1]); destroy(item);
        }
        template<typename Visitor>
        static void visit(node const* item, ::std::uint64_t first, ::std::uint64_t last, Visitor& visitor) noexcept
        {
            if(!item) { return; }
            auto const& v{item->value};
            if(v.first > first) { visit(item->child[0],first,last,visitor); }
            if(v.first <= last && v.last >= first) { visitor(v); }
            if(v.last < last) { visit(item->child[1],first,last,visitor); }
        }
        [[nodiscard,gnu::always_inline]] bool tree_may_intersect(::std::uint64_t first, ::std::uint64_t last) const noexcept
        { return first <= tree_last_ && tree_first_ <= last; }
        [[nodiscard,gnu::noinline,gnu::cold]] bool tree_intersects_slow(::std::uint64_t first, ::std::uint64_t last) noexcept
        {
            ::std::uint64_t low{}, high{UINT64_MAX};
            for(auto* item=root_; item;)
            {
                auto const& value{item->value};
                if(value.first > last) { high=value.first-1u; item=item->child[0]; }
                else if(value.last < first) { low=value.last+1u; item=item->child[1]; }
                else { return true; }
            }
            tree_gap_first_=low;
            tree_gap_last_=high;
            return false;
        }
        // Remember the interval between adjacent tree extents. Repeated stack
        // claims in that interval need no tree traversal under the same lease.
        [[nodiscard,gnu::always_inline]] bool tree_intersects(::std::uint64_t first, ::std::uint64_t last) noexcept
        {
            if((tree_gap_first_ <= first && last <= tree_gap_last_) || !tree_may_intersect(first,last)) { return false; }
            return tree_intersects_slow(first,last);
        }
        template<typename Visitor>
        void visit_tree(::std::uint64_t first, ::std::uint64_t last, Visitor& visitor) const noexcept
        {
            if((tree_gap_first_ <= first && last <= tree_gap_last_) || !tree_may_intersect(first,last)) { return; }
            visit(root_,first,last,visitor);
        }
    public:
        // Checkpoint staging uses add(), one charged tree node per portable row.
        static constexpr ::std::size_t bytes_per_extent{sizeof(node) + sizeof(::uwvm2::utils::allocator::resource::byte_header)};
        constexpr managed_allocations() noexcept = default;
        managed_allocations(managed_allocations const&) = delete;
        managed_allocations& operator=(managed_allocations const&) = delete;
        constexpr ~managed_allocations() { reset(); }
        constexpr void reset() noexcept
        {
            if(root_) { clear(root_); root_=nullptr; }
            if(spare_nodes_) { drain_spare_nodes(); }
            if(recent_page_ || spare_table_) { clear_pages(); }
            reserved_count_=0u;
            spill_count_=0u;
            tree_reserved_count_=0u;
            spill_reserved_count_=0u;
            spill_reserved_mask_=0u;
            reserved_pages_mask_=0u;
            tree_first_=UINT64_MAX;
            tree_last_=0;
            tree_gap_first_=UINT64_MAX;
            tree_gap_last_=0;
        }
        constexpr void take(managed_allocations& other) noexcept
        {
            reset();
            root_=::std::exchange(other.root_,nullptr);
            recent_page_=::std::exchange(other.recent_page_,nullptr);
            recent_page2_=::std::exchange(other.recent_page2_,nullptr);
            recent_page3_=::std::exchange(other.recent_page3_,nullptr);
            recent_page4_=::std::exchange(other.recent_page4_,nullptr);
            spare_table_=::std::exchange(other.spare_table_,nullptr);
            spare_nodes_=::std::exchange(other.spare_nodes_,nullptr);
            spare_node_count_=::std::exchange(other.spare_node_count_,0u);
            reserved_count_=::std::exchange(other.reserved_count_,0u);
            spill_count_=::std::exchange(other.spill_count_,0u);
            tree_reserved_count_=::std::exchange(other.tree_reserved_count_,0u);
            spill_reserved_count_=::std::exchange(other.spill_reserved_count_,0u);
            spill_reserved_mask_=::std::exchange(other.spill_reserved_mask_,0u);
            reserved_pages_mask_=::std::exchange(other.reserved_pages_mask_,0u);
            tree_first_=::std::exchange(other.tree_first_,UINT64_MAX);
            tree_last_=::std::exchange(other.tree_last_,0);
            tree_gap_first_=::std::exchange(other.tree_gap_first_,UINT64_MAX);
            tree_gap_last_=::std::exchange(other.tree_gap_last_,0);
        }
        [[nodiscard,gnu::always_inline]] bool empty() const noexcept
        { return !root_ && (!recent_page_ || (recent_page_->table ? recent_page_->table->nonempty_pages == 0u : !recent_page_->starts)); }
        [[nodiscard,gnu::always_inline]] bool has_reserved() const noexcept
        { return reserved_count_ != 0u; }

        // Visit in linear-address order, including ranges spanning both stores.
        template<typename Visitor>
        void visit(::std::uint64_t first,::std::uint64_t last,Visitor&& visitor) const noexcept
        {
            if(first > last) { return; }
            auto visit_one = [&](page const& entry) noexcept -> bool
            {
                for(auto mask{starts_in(entry,first,last)};mask;mask &= mask-1u)
                {
                    auto const bit{static_cast<unsigned>(::std::countr_zero(mask))};
                    auto const current{unpack_slot(entry.number, bit, entry.slots[bit].value)};
                    if(first < current.first) { visit_tree(first,current.first-1u,visitor); }
                    visitor(current);
                    if(current.last >= last) { return true; }
                    first=current.last+1u;
                }
                return false;
            };
            if(recent_page_)
            {
                auto const lo_page{first / page_granules};
                auto const hi_page{last / page_granules};
                auto const start_page{lo_page > 0u ? lo_page - 1u : 0u};
                if(!recent_page_->table)
                {
                    if(recent_page_->number >= start_page && recent_page_->number <= hi_page)
                    {
                        if(visit_one(*recent_page_)) { return; }
                    }
                }
                else if(hi_page - start_page <= 64u)
                {
                    for(::std::uint64_t p{start_page}; ; ++p)
                    {
                        if(auto const* entry = lookup_page(p))
                        {
                            if(visit_one(*entry)) { return; }
                        }
                        if(p == hi_page) { break; }
                    }
                }
                else
                {
                    auto const cmp{[](page const* a, page const* b) noexcept { return a->number < b->number; }};
                    constexpr ::std::size_t batch_cap{512u};
                    page const* buf[batch_cap];
                    ::std::uint64_t cursor{start_page};
                    for(;;)
                    {
                        ::std::size_t count{};
                        bool truncated{};
                        for(auto const* entry = recent_page_->table->first; entry; entry = entry->next)
                        {
                            if(entry->number < cursor || entry->number > hi_page) { continue; }
                            if(count < batch_cap)
                            {
                                buf[count++] = entry;
                                if(count == batch_cap) { ::std::make_heap(buf, buf + batch_cap, cmp); }
                            }
                            else
                            {
                                truncated = true;
                                if(entry->number < buf[0]->number)
                                {
                                    ::std::pop_heap(buf, buf + batch_cap, cmp);
                                    buf[batch_cap - 1u] = entry;
                                    ::std::push_heap(buf, buf + batch_cap, cmp);
                                }
                            }
                        }
                        if(count == 0u) { break; }
                        ::std::sort(buf, buf + count, cmp);
                        for(::std::size_t i{}; i != count; ++i)
                        {
                            if(visit_one(*buf[i])) { return; }
                        }
                        if(!truncated || buf[count - 1u]->number == hi_page) { break; }
                        cursor = buf[count - 1u]->number + 1u;
                    }
                }
            }
            visit_tree(first,last,visitor);
        }

    private:
        template<typename Visitor>
        [[gnu::always_inline]] static void visit_page_slice(page const* entry,
                                                            unsigned start, unsigned end, Visitor& visitor) noexcept
        {
            if(entry)
            {
                for(auto mask{starts_in_page(*entry,start,end)};mask;mask &= mask-1u)
                {
                    auto const bit{static_cast<unsigned>(::std::countr_zero(mask))};
                    visitor(unpack_slot(entry->number, bit, entry->slots[bit].value));
                }
            }
        }
        template<typename Visitor>
        [[gnu::always_inline]] static void visit_prev_spill(page const* prev, ::std::uint64_t first, Visitor& visitor) noexcept
        {
            if(prev && prev->spill_starts)
            {
                auto const bit{static_cast<unsigned>(::std::countr_zero(prev->spill_starts))};
                auto const rec{unpack_slot(prev->number, bit, prev->slots[bit].value)};
                if(rec.last >= first) { visitor(rec); }
            }
        }
    public:
        // Borrowed from this directory for an insertion in the visited window,
        // under the same lease and before the next directory mutation.
        class insertion_page
        {
            friend class managed_allocations;
            page* entry_;
            explicit insertion_page(page* entry) noexcept : entry_{entry} {}
        public:
            [[nodiscard]] explicit operator bool() const noexcept { return entry_ != nullptr; }
        };
        // Release a newly opened empty page if a speculative transition aborts before insertion.
        [[gnu::always_inline]] void discard_empty_page(insertion_page target) noexcept
        {
            if(auto* entry = target.entry_; entry && entry->table && !entry->starts)
            { close_page(entry); }
        }
        // Zero-allocation leaf page lookup for callers that already proved
        // reserved_count_ == 0 and shadow[first..last] == 0. Never calls open_page.
        [[nodiscard,gnu::always_inline]] insertion_page try_unreserved_page_fast(::std::uint64_t number) const noexcept
        {
            return insertion_page{lookup_page(number)};
        }
        struct leaf_reserved_slow_result
        {
            ::std::uint8_t const* reserved_center{};
            ::std::uint32_t extra_excluded{};
            bool ok{};
        };
        // Cold out-of-line boundary/spill/tree handler for 1-granule leaf reserved checks.
        // Returning a 16-byte register-pair struct by value avoids stack spills in the
        // hot bridge, and preserve_most eliminates callee-saved register pushes on x64/arm64.
        template<unsigned Neighbors>
#if defined(__clang__) && defined(__linux__) && defined(__x86_64__)
#if __has_cpp_attribute(clang::preserve_all)
        [[nodiscard,gnu::noinline,gnu::cold,clang::preserve_all]]
#elif __has_cpp_attribute(clang::preserve_most)
        [[nodiscard,gnu::noinline,gnu::cold,clang::preserve_most]]
#else
        [[nodiscard,gnu::noinline,gnu::cold]]
#endif
#elif defined(__clang__) && defined(__aarch64__)
#if __has_cpp_attribute(clang::preserve_most)
        [[nodiscard,gnu::noinline,gnu::cold,clang::preserve_most]]
#else
        [[nodiscard,gnu::noinline,gnu::cold]]
#endif
#else
        [[nodiscard,gnu::noinline,gnu::cold]]
#endif
        static leaf_reserved_slow_result check_leaf_one_page_reserved_slow(
            managed_allocations* self, page const* entry, ::std::uint64_t first) noexcept
        {
            leaf_reserved_slow_result res{};
            auto const number{first / page_granules};
            if(self->tree_reserved_count_ != 0u) [[unlikely]]
            {
                auto const lo{first - Neighbors}, hi{first + Neighbors};
                if(self->tree_intersects(lo, hi)) { return res; }
            }
            auto const start{static_cast<unsigned>(first % page_granules)};
            auto forbid_span = [&](::std::uint8_t const* data, ::std::size_t n) noexcept
            {
                ::std::uint32_t m{};
                for(::std::size_t i{}; i != n; ++i) { m |= UINT32_C(1) << (data[i] & 15u); }
                res.extra_excluded |= m;
            };
            page const* prev{};
            bool prev_looked_up{};
            if(self->has_spill_reserved_for(number) && start < (max_indexed_span - 1u) + Neighbors && number > 0u && entry->table) [[unlikely]]
            {
                prev = self->lookup_page(number - 1u);
                prev_looked_up = true;
                if(prev && prev->spill_starts)
                {
                    auto const pbit{static_cast<unsigned>(::std::countr_zero(prev->spill_starts))};
                    auto const word{prev->slots[pbit].value};
                    auto const pend{pbit + (word & 0xffu)};
                    if(pend >= page_granules + start) [[unlikely]] { return res; }
                    if(((word >> 24u) & 1u) == 0u && pend + Neighbors >= page_granules + start)
                    { res.extra_excluded |= UINT32_C(1) << ((word >> 8u) & 15u); }
                }
            }
            if(entry->reserved_starts != 0u)
            {
                if(entry->reserved_colors[start] != 0u) [[unlikely]] { return res; }
                // reserved_colors_pad_[8] zero-pads left of granule 0, and
                // reserved_colors[64..95] already carries any spill of entry onto number + 1.
                res.reserved_center = entry->reserved_colors + start;
            }
            if(start < Neighbors && number > 0u && entry->table && self->page_bucket_has_reserved(number - 1u))
            {
                if(!prev_looked_up) { prev = self->lookup_page(number - 1u); }
                if(prev && prev->reserved_starts != 0u)
                {
                    auto const from_prev{Neighbors - start};
                    forbid_span(prev->reserved_colors + page_granules - from_prev, from_prev);
                }
            }
            else if(start + Neighbors >= page_granules && entry->table && self->page_bucket_has_reserved(number + 1u))
            {
                if(auto const* next = self->lookup_page(number + 1u); next && next->reserved_starts != 0u)
                { forbid_span(next->reserved_colors, start + Neighbors - page_granules + 1u); }
            }
            res.ok = true;
            return res;
        }
        // Call-free unified leaf page lookup for 1-granule claim/claimz/reserve.
        // Precondition: caller has already proved shadow[first] == 0 and will
        // forbid shadow[first-Neighbors..first-1] and shadow[first+1..first+Neighbors].
        template<unsigned Neighbors, bool ExpectReserved = false>
        [[nodiscard,gnu::always_inline]] insertion_page try_leaf_one_page(
            ::std::uint64_t first, ::std::uint8_t const*& reserved_center, unsigned& extra_excluded) noexcept
        {
            static_assert(Neighbors > 0u && Neighbors <= 8u && Neighbors * 2u < page_granules);
            reserved_center = nullptr;
            extra_excluded = 0u;
            auto const number{first / page_granules};
            auto* const entry{lookup_page_touch(number)};
            if(!entry) [[unlikely]] { return insertion_page{nullptr}; }
            if constexpr(ExpectReserved)
            {
                if(reserved_count_ == 0u) [[unlikely]] { return insertion_page{entry}; }
            }
            else
            {
                if(reserved_count_ == 0u) { return insertion_page{entry}; }
            }
            auto const start{static_cast<unsigned>(first % page_granules)};
            if(((tree_reserved_count_ | spill_reserved_count_) == 0u) &&
               ((start - Neighbors) < (page_granules - 2u * Neighbors))) [[likely]]
            {
                if(entry->reserved_starts != 0u)
                {
                    if(entry->reserved_colors[start] != 0u) [[unlikely]] { return insertion_page{nullptr}; }
                    reserved_center = entry->reserved_colors + start;
                }
                return insertion_page{entry};
            }
            bool const tree_clear{tree_reserved_count_ == 0u ||
                (tree_gap_first_ <= first - Neighbors && first + Neighbors <= tree_gap_last_) ||
                !tree_may_intersect(first - Neighbors, first + Neighbors)};
            if(tree_clear && (!has_spill_reserved_for(number) || start >= (max_indexed_span - 1u) + Neighbors)) [[likely]]
            {
                bool const edges_clear{
                    ((start - Neighbors) < (page_granules - 2u * Neighbors)) ||
                    (start < Neighbors ? (number == 0u || !page_bucket_has_reserved(number - 1u))
                                       : !page_bucket_has_reserved(number + 1u))};
                if(edges_clear) [[likely]]
                {
                    if(entry->reserved_starts != 0u)
                    {
                        if(entry->reserved_colors[start] != 0u) [[unlikely]] { return insertion_page{nullptr}; }
                        reserved_center = entry->reserved_colors + start;
                    }
                    return insertion_page{entry};
                }
            }
            auto const slow{check_leaf_one_page_reserved_slow<Neighbors>(this, entry, first)};
            if(!slow.ok) [[unlikely]] { return insertion_page{nullptr}; }
            reserved_center = slow.reserved_center;
            extra_excluded = slow.extra_excluded;
            return insertion_page{entry};
        }
        // Call-free unified leaf page lookup for short (2..64 granule) claim/claimz/reserve.
        template<unsigned Neighbors, bool ExpectReserved = false, typename CheckZero, typename ForbidPair, typename ForbidSpan>
        [[nodiscard,gnu::always_inline]] insertion_page try_leaf_short_page(
            ::std::uint64_t first, ::std::size_t count,
            CheckZero&& check_zero, ForbidPair&& forbid_pair, ForbidSpan&& forbid_span) noexcept
        {
            static_assert(Neighbors > 0u && Neighbors <= 8u && Neighbors * 2u < page_granules);
            auto const number{first / page_granules};
            auto* const entry{lookup_page_touch(number)};
            if(!entry) [[unlikely]] { return insertion_page{nullptr}; }
            if constexpr(ExpectReserved)
            {
                if(reserved_count_ == 0u) [[unlikely]] { return insertion_page{entry}; }
            }
            else
            {
                if(reserved_count_ == 0u) { return insertion_page{entry}; }
            }
            auto const start{static_cast<unsigned>(first % page_granules)};
            auto const end{start + static_cast<unsigned>(count - 1u)};
            page const* next{};
            bool next_looked_up{};
            if(end >= page_granules && entry->table && page_bucket_has_reserved(number + 1u)) [[unlikely]]
            {
                next = lookup_page(number + 1u);
                next_looked_up = true;
                if(next != nullptr)
                {
                    auto const spill_end{end - page_granules};
                    auto const spill_mask{UINT64_MAX >> (page_granules - 1u - spill_end)};
                    if(next->starts & spill_mask) [[unlikely]] { return insertion_page{nullptr}; }
                }
            }
            auto const r_lo{end + 1u};
            auto const r_hi{end + Neighbors};
            if(((tree_reserved_count_ | spill_reserved_count_) == 0u) && entry->reserved_starts == 0u) [[likely]]
            {
                bool const left_clear{start >= Neighbors || number == 0u || !page_bucket_has_reserved(number - 1u)};
                bool const right_clear{
                    r_hi < page_granules ||
                    (!page_bucket_has_reserved(number + 1u) &&
                     (r_hi < 2u * page_granules || !page_bucket_has_reserved(number + 2u)))};
                if(left_clear && right_clear) [[likely]] { return insertion_page{entry}; }
            }
            if(tree_reserved_count_ != 0u) [[unlikely]]
            {
                auto const lo{first - Neighbors}, hi{first + count - 1u + Neighbors};
                if(tree_intersects(lo, hi)) { return insertion_page{nullptr}; }
            }
            page const* prev{};
            bool prev_looked_up{};
            if(has_spill_reserved_for(number) && start < (max_indexed_span - 1u) + Neighbors && number > 0u && entry->table) [[unlikely]]
            {
                prev = lookup_page(number - 1u);
                prev_looked_up = true;
                if(prev && prev->spill_starts)
                {
                    auto const pbit{static_cast<unsigned>(::std::countr_zero(prev->spill_starts))};
                    auto const word{prev->slots[pbit].value};
                    auto const pend{pbit + (word & 0xffu)};
                    if(pend >= page_granules + start) [[unlikely]] { return insertion_page{nullptr}; }
                    if(((word >> 24u) & 1u) == 0u && pend + Neighbors >= page_granules + start)
                    {
                        ::std::uint8_t const stag{static_cast<::std::uint8_t>((word >> 8u) & 0xffu)};
                        forbid_span(::std::span<::std::uint8_t const>{&stag, 1u});
                    }
                }
            }
            if(entry->reserved_starts != 0u)
            {
                if(!check_zero(entry->reserved_colors + start, count)) [[unlikely]] { return insertion_page{nullptr}; }
                // reserved_colors_pad_[8] zero-pads left of granule 0, and
                // reserved_colors[64..127] holds any spill from entry onto number + 1.
                using colors = ::std::span<::std::uint8_t const, Neighbors>;
                if(r_hi < page_granules + max_indexed_span) [[likely]]
                {
                    forbid_pair(colors{entry->reserved_colors + start - Neighbors, Neighbors},
                                colors{entry->reserved_colors + r_lo, Neighbors});
                }
                else
                {
                    forbid_pair(colors{entry->reserved_colors + start - Neighbors, Neighbors},
                                colors{entry->reserved_colors_pad_, Neighbors});
                    constexpr unsigned max_idx{page_granules + max_indexed_span - 2u};
                    if(r_lo <= max_idx)
                    {
                        auto const r_clamped{r_hi <= max_idx ? r_hi : max_idx};
                        forbid_span(::std::span<::std::uint8_t const>{entry->reserved_colors + r_lo, r_clamped - r_lo + 1u});
                    }
                }
            }
            if(start < Neighbors && number > 0u && entry->table && page_bucket_has_reserved(number - 1u))
            {
                if(!prev_looked_up) { prev = lookup_page(number - 1u); }
                if(prev && prev->reserved_starts != 0u)
                {
                    auto const from_prev{Neighbors - start};
                    forbid_span(::std::span<::std::uint8_t const>{prev->reserved_colors + page_granules - from_prev, from_prev});
                }
            }
            if(r_hi >= page_granules && entry->table && page_bucket_has_reserved(number + 1u))
            {
                if(!next_looked_up) { next = lookup_page(number + 1u); }
                if(next && next->reserved_starts != 0u)
                {
                    auto const n_lo{r_lo >= page_granules ? r_lo - page_granules : 0u};
                    if(n_lo < page_granules)
                    {
                        auto const n_hi{r_hi - page_granules};
                        auto const n_clamped{n_hi < page_granules ? n_hi : page_granules - 1u};
                        forbid_span(::std::span<::std::uint8_t const>{next->reserved_colors + n_lo, n_clamped - n_lo + 1u});
                    }
                }
            }
            if(r_hi >= 2u * page_granules && entry->table && page_bucket_has_reserved(number + 2u)) [[unlikely]]
            {
                if(auto const* next2 = lookup_page(number + 2u); next2 && next2->reserved_starts != 0u)
                {
                    auto const n2_lo{r_lo >= 2u * page_granules ? r_lo - 2u * page_granules : 0u};
                    auto const n2_hi{r_hi - 2u * page_granules};
                    forbid_span(::std::span<::std::uint8_t const>{next2->reserved_colors + n2_lo, n2_hi - n2_lo + 1u});
                }
            }
            return insertion_page{entry};
        }
        // Fast O(1) proof that no managed extent intersects [lo, hi] (for raw tag writes).
        // Uses and populates the tree gap cache under the caller's exclusive lease.
        [[nodiscard,gnu::always_inline]] bool has_no_extent_in_window(::std::uint64_t lo, ::std::uint64_t hi) noexcept
        {
            if(tree_intersects(lo, hi)) { return false; }
            if(!recent_page_) { return true; }
            auto const lo_page{lo / page_granules};
            auto const hi_page{hi / page_granules};
            if(hi_page - lo_page > 1u) { return false; }
            if(spill_count_ != 0u && lo_page > 0u) [[unlikely]]
            {
                if(auto const* prev = lookup_page(lo_page - 1u); prev && prev->spill_starts)
                {
                    auto const pbit{static_cast<unsigned>(::std::countr_zero(prev->spill_starts))};
                    auto const pend{pbit + (prev->slots[pbit].value & 0xffu)};
                    if(pend >= page_granules + static_cast<unsigned>(lo % page_granules)) { return false; }
                }
            }
            if(auto const* e0 = lookup_page(lo_page))
            {
                auto const s0{static_cast<unsigned>(lo % page_granules)};
                auto const e0_end{lo_page == hi_page ? static_cast<unsigned>(hi % page_granules) : page_granules - 1u};
                if(starts_in_page(*e0, s0, e0_end) != 0u) { return false; }
            }
            if(lo_page != hi_page)
            {
                if(auto const* e1 = lookup_page(hi_page))
                {
                    if(starts_in_page(*e1, 0u, static_cast<unsigned>(hi % page_granules)) != 0u) { return false; }
                }
            }
            return true;
        }
        // The extent may span up to max_indexed_span granules (crossing at most one
        // page boundary). Its exclusion radius can reach either adjacent page.
        template<unsigned Neighbors = 0u, typename Visitor>
        [[gnu::noinline,gnu::cold]] insertion_page visit_indexed_window(::std::uint64_t first, ::std::uint64_t last, Visitor&& visitor) noexcept
        {
            static_assert(Neighbors < page_granules);
            auto const number{first/page_granules};
            auto const lo{first-Neighbors}, hi{last+Neighbors};
            if(last < first || last - first >= max_indexed_span || lo > first || hi < last || tree_intersects(lo,hi))
            { return insertion_page{nullptr}; }
            auto* entry{lookup_page(number)};
            auto const lo_page{lo / page_granules};
            auto const hi_page{hi / page_granules};
            if(spill_count_ != 0u && lo_page > 0u) [[unlikely]] { visit_prev_spill(lookup_page(lo_page - 1u), lo, visitor); }
            for(::std::uint64_t p{lo_page}; p <= hi_page; ++p)
            {
                auto const* cur{p == number ? entry : lookup_page(p)};
                if(!cur) { continue; }
                auto const s{p == lo_page ? static_cast<unsigned>(lo % page_granules) : 0u};
                auto const e{p == hi_page ? static_cast<unsigned>(hi % page_granules) : page_granules - 1u};
                visit_page_slice(cur, s, e, visitor);
            }
            if(!entry) { entry = open_page(number); }
            return insertion_page{entry};
        }
        // Every issued color, including pending reservations and cross-page extents
        // up to max_indexed_span granules, is checked without walking extent records.
        // Precondition: caller has already proved shadow[first..last] == 0 and will
        // forbid all backing shadow colors in [first-Neighbors..first-1] and
        // [last+1..last+Neighbors].
        template<unsigned Neighbors, typename ForbidPair, typename ForbidOne>
        [[nodiscard,gnu::always_inline]] insertion_page visit_indexed_colors(::std::uint64_t first, ::std::uint64_t last,
                                                                              ForbidPair&& forbid_pair,
                                                                              ForbidOne&& forbid_one) noexcept
        {
            static_assert(Neighbors > 0u && Neighbors * 2u < page_granules);
            if(last < first || last - first >= max_indexed_span || first < Neighbors) { return insertion_page{nullptr}; }
            auto const number{first/page_granules};
            // When no inactive reserve() extents exist anywhere in this directory,
            // every active extent (page, spill, or AVL tree) has a nonzero tag in
            // every granule of shadow[item.first..item.last]. Since caller proved
            // shadow[first..last] == 0, overlap is impossible and every active
            // neighbor's color is already present in the shadow window.
            if(reserved_count_ == 0u) [[likely]]
            {
                auto* entry{lookup_page(number)};
                if(!entry) [[unlikely]] { entry = open_page(number); }
                return insertion_page{entry};
            }
            if(tree_reserved_count_ != 0u && tree_intersects(first-Neighbors,last+Neighbors)) { return insertion_page{nullptr}; }
            auto const start{static_cast<unsigned>(first % page_granules)};
            auto const end{start + static_cast<unsigned>(last - first)}; // [0 .. 94]
            auto* entry{lookup_page(number)};
            if(entry && entry->reserved_starts != 0u)
            {
                auto const entry_end{end < page_granules ? end : page_granules - 1u};
                if(starts_in_page(*entry,start,entry_end)) { return insertion_page{nullptr}; }
            }
            page const* prev{};
            bool prev_looked_up{};
            if(spill_reserved_count_ != 0u && start < (max_indexed_span - 1u) + Neighbors && number > 0u && recent_page_) [[unlikely]]
            {
                prev = lookup_page(number - 1u);
                prev_looked_up = true;
                if(prev && prev->spill_starts)
                {
                    auto const pbit{static_cast<unsigned>(::std::countr_zero(prev->spill_starts))};
                    auto const word{prev->slots[pbit].value};
                    auto const pend{pbit + (word & 0xffu)};
                    if(pend >= page_granules + start) { return insertion_page{nullptr}; }
                    if(((word >> 24u) & 1u) == 0u && pend + Neighbors >= page_granules + start)
                    { forbid_one(static_cast<::std::uint8_t>((word >> 8u) & 0xffu)); }
                }
            }
            page const* next{};
            bool next_looked_up{};
            if(end >= page_granules && recent_page_) [[unlikely]]
            {
                next = lookup_page(number + 1u);
                next_looked_up = true;
                if(next)
                {
                    auto const spill_end{end - page_granules}; // [0 .. 62]
                    auto const spill_mask{UINT64_MAX >> (page_granules - 1u - spill_end)};
                    if(next->starts & spill_mask) { return insertion_page{nullptr}; }
                }
            }
            if(!entry) [[unlikely]]
            {
                entry = open_page(number);
                if(!entry) { return insertion_page{nullptr}; }
            }
            // Common in-page case with zero boundary crossings:
            if(start >= Neighbors && end + Neighbors < page_granules)
            {
                if(entry->reserved_starts != 0u)
                {
                    using colors = ::std::span<::std::uint8_t const,Neighbors>;
                    forbid_pair(colors{entry->reserved_colors+start-Neighbors,Neighbors},
                                colors{entry->reserved_colors+end+1u,Neighbors});
                }
                return insertion_page{entry};
            }
            // Left neighbors [first - Neighbors .. first - 1]:
            if(start >= Neighbors)
            {
                if(entry->reserved_starts != 0u)
                {
                    forbid_pair(::std::span<::std::uint8_t const,Neighbors>{entry->reserved_colors+start-Neighbors,Neighbors},
                                ::std::span<::std::uint8_t const>{});
                }
            }
            else
            {
                if(start > 0u && entry->reserved_starts != 0u)
                {
                    forbid_pair(::std::span<::std::uint8_t const>{entry->reserved_colors,start},
                                ::std::span<::std::uint8_t const>{});
                }
                if(!prev_looked_up && number > 0u && entry->table) { prev = lookup_page(number - 1u); }
                if(prev && prev->reserved_starts != 0u)
                {
                    auto const from_prev{Neighbors - start};
                    forbid_pair(::std::span<::std::uint8_t const>{prev->reserved_colors + page_granules - from_prev, from_prev},
                                ::std::span<::std::uint8_t const>{});
                }
            }
            // Right neighbors [last + 1 .. last + Neighbors]:
            auto const r_lo{end + 1u};
            auto const r_hi{end + Neighbors};
            if(entry->reserved_starts != 0u && r_lo < page_granules + max_indexed_span - 1u)
            {
                auto const max_idx{page_granules + max_indexed_span - 2u};
                auto const r_clamped{r_hi <= max_idx ? r_hi : max_idx};
                forbid_pair(::std::span<::std::uint8_t const>{entry->reserved_colors + r_lo, r_clamped - r_lo + 1u},
                            ::std::span<::std::uint8_t const>{});
            }
            if(r_hi >= page_granules)
            {
                if(!next_looked_up && entry->table) { next = lookup_page(number + 1u); }
                if(next && next->reserved_starts != 0u)
                {
                    auto const n_lo{r_lo >= page_granules ? r_lo - page_granules : 0u};
                    if(n_lo < page_granules)
                    {
                        auto const n_hi{r_hi - page_granules};
                        auto const n_clamped{n_hi < page_granules ? n_hi : page_granules - 1u};
                        forbid_pair(::std::span<::std::uint8_t const>{next->reserved_colors + n_lo, n_clamped - n_lo + 1u},
                                    ::std::span<::std::uint8_t const>{});
                    }
                }
            }
            if(r_hi >= 2u * page_granules && entry->table) [[unlikely]]
            {
                if(auto const* next2 = lookup_page(number + 2u); next2 && next2->reserved_starts != 0u)
                {
                    auto const n2_lo{r_lo >= 2u * page_granules ? r_lo - 2u * page_granules : 0u};
                    auto const n2_hi{r_hi - 2u * page_granules};
                    forbid_pair(::std::span<::std::uint8_t const>{next2->reserved_colors + n2_lo, n2_hi - n2_lo + 1u},
                                ::std::span<::std::uint8_t const>{});
                }
            }
            return insertion_page{entry};
        }
        // Specialized single-granule version of visit_indexed_colors (no cross-page
        // span, no end-boundary check, minimal register/branch pressure).
        template<unsigned Neighbors, typename ForbidPair, typename ForbidOne>
        [[nodiscard,gnu::always_inline]] insertion_page visit_indexed_colors_one(::std::uint64_t first,
                                                                                  ForbidPair&& forbid_pair,
                                                                                  ForbidOne&& forbid_one) noexcept
        {
            static_assert(Neighbors > 0u && Neighbors * 2u < page_granules);
            if(first < Neighbors) { return insertion_page{nullptr}; }
            auto const number{first / page_granules};
            if(reserved_count_ == 0u) [[likely]]
            {
                auto* entry{lookup_page(number)};
                if(!entry) [[unlikely]] { entry = open_page(number); }
                return insertion_page{entry};
            }
            if(tree_reserved_count_ != 0u && tree_intersects(first-Neighbors,first+Neighbors)) { return insertion_page{nullptr}; }
            auto const start{static_cast<unsigned>(first % page_granules)};
            auto* entry{lookup_page(number)};
            if(entry && entry->reserved_starts != 0u)
            {
                if(entry->reserved_colors[start] != 0u) [[unlikely]] { return insertion_page{nullptr}; }
            }
            page const* prev{};
            bool prev_looked_up{};
            if(spill_reserved_count_ != 0u && start < (max_indexed_span - 1u) + Neighbors && number > 0u && recent_page_) [[unlikely]]
            {
                prev = lookup_page(number - 1u);
                prev_looked_up = true;
                if(prev && prev->spill_starts)
                {
                    auto const pbit{static_cast<unsigned>(::std::countr_zero(prev->spill_starts))};
                    auto const word{prev->slots[pbit].value};
                    auto const pend{pbit + (word & 0xffu)};
                    if(pend >= page_granules + start) { return insertion_page{nullptr}; }
                    if(((word >> 24u) & 1u) == 0u && pend + Neighbors >= page_granules + start)
                    { forbid_one(static_cast<::std::uint8_t>((word >> 8u) & 0xffu)); }
                }
            }
            if(!entry) [[unlikely]]
            {
                entry = open_page(number);
                if(!entry) { return insertion_page{nullptr}; }
            }
            if(start >= Neighbors && start + Neighbors < page_granules)
            {
                if(entry->reserved_starts != 0u)
                {
                    using colors = ::std::span<::std::uint8_t const,Neighbors>;
                    forbid_pair(colors{entry->reserved_colors+start-Neighbors,Neighbors},
                                colors{entry->reserved_colors+start+1u,Neighbors});
                }
                return insertion_page{entry};
            }
            if(start >= Neighbors)
            {
                if(entry->reserved_starts != 0u)
                {
                    forbid_pair(::std::span<::std::uint8_t const,Neighbors>{entry->reserved_colors+start-Neighbors,Neighbors},
                                ::std::span<::std::uint8_t const>{});
                }
            }
            else
            {
                if(start > 0u && entry->reserved_starts != 0u)
                {
                    forbid_pair(::std::span<::std::uint8_t const>{entry->reserved_colors,start},
                                ::std::span<::std::uint8_t const>{});
                }
                if(!prev_looked_up && number > 0u && entry->table) { prev = lookup_page(number - 1u); }
                if(prev && prev->reserved_starts != 0u)
                {
                    auto const from_prev{Neighbors - start};
                    forbid_pair(::std::span<::std::uint8_t const>{prev->reserved_colors + page_granules - from_prev, from_prev},
                                ::std::span<::std::uint8_t const>{});
                }
            }
            auto const r_lo{start + 1u};
            auto const r_hi{start + Neighbors};
            if(entry->reserved_starts != 0u)
            {
                auto const r_clamped{r_hi < page_granules ? r_hi : page_granules - 1u};
                if(r_lo <= r_clamped)
                {
                    forbid_pair(::std::span<::std::uint8_t const>{entry->reserved_colors + r_lo, r_clamped - r_lo + 1u},
                                ::std::span<::std::uint8_t const>{});
                }
            }
            if(r_hi >= page_granules && entry->table)
            {
                if(auto const* next = lookup_page(number + 1u); next && next->reserved_starts != 0u)
                {
                    auto const n_hi{r_hi - page_granules};
                    forbid_pair(::std::span<::std::uint8_t const>{next->reserved_colors, n_hi + 1u},
                                ::std::span<::std::uint8_t const>{});
                }
            }
            return insertion_page{entry};
        }
        template<typename Visitor>
        insertion_page visit_near(::std::uint64_t first,::std::uint64_t last,Visitor&& visitor) const noexcept
        {
            if(!recent_page_) { visit_tree(first,last,visitor); return insertion_page{nullptr}; }
            auto const lo{first/page_granules}, hi{last/page_granules};
            if(hi-lo > 1u) { visit(first,last,visitor); return insertion_page{nullptr}; }
            if(spill_count_ != 0u && lo > 0u) { visit_prev_spill(lookup_page(lo - 1u), first, visitor); }
            auto* entry{lookup_page(lo)};
            auto const start=static_cast<unsigned>(first % page_granules);
            auto const end=static_cast<unsigned>(last % page_granules);
            visit_page_slice(entry,start,lo == hi ? end : page_granules-1u,visitor);
            if(lo != hi) { visit_page_slice(lookup_page(hi),0u,end,visitor); }
            visit_tree(first,last,visitor);
            return insertion_page{lo == hi ? entry : nullptr};
        }

        [[nodiscard]] bool is_permanent_active_granule(::std::uint64_t granule) const noexcept
        {
            bool found{};
            static_cast<void>(visit_near(granule, granule, [&](extent const& item) noexcept
            {
                if(item.permanent && item.active && item.first <= granule && granule <= item.last)
                { found = true; }
            }));
            return found;
        }

        // Borrowed until the next directory mutation, under this owner's lease.
        // Indexed hits carry their 32-bit compact slot word directly; tree hits
        // carry a pointer to their AVL node extent.
        class location
        {
            friend class managed_allocations;
            extent* tree_item_{};
            page* page_{};
            unsigned bit_{};
            ::std::uint32_t slot_{};
            location(extent* tree_item, page* entry, unsigned bit = 0u, ::std::uint32_t slot = 0u) noexcept
                : tree_item_{tree_item}, page_{entry}, bit_{bit}, slot_{slot} {}
        public:
            [[nodiscard,gnu::always_inline]] explicit operator bool() const noexcept { return tree_item_ != nullptr || page_ != nullptr; }
            [[nodiscard,gnu::always_inline]] bool active() const noexcept
            { return tree_item_ ? tree_item_->active : ((slot_ >> 24u) & 1u) != 0u; }
            [[nodiscard,gnu::always_inline]] bool permanent() const noexcept
            { return tree_item_ ? tree_item_->permanent : ((slot_ >> 25u) & 1u) != 0u; }
            [[nodiscard,gnu::always_inline]] ::std::uint8_t tag() const noexcept
            { return tree_item_ ? tree_item_->tag : static_cast<::std::uint8_t>((slot_ >> 8u) & 0xffu); }
            [[nodiscard,gnu::always_inline]] ::std::uint8_t parent() const noexcept
            { return tree_item_ ? tree_item_->parent : static_cast<::std::uint8_t>((slot_ >> 16u) & 0xffu); }
        };

        [[nodiscard,gnu::always_inline]] location locate_indexed(::std::uint64_t first,::std::uint64_t last) noexcept
        {
            if(last < first || last - first >= max_indexed_span) { return {nullptr,nullptr}; }
            if(auto* entry=lookup_page(first/page_granules))
            {
                auto const bit{static_cast<unsigned>(first % page_granules)};
                if(entry->starts & (::std::uint64_t{1} << bit))
                {
                    auto const word{entry->slots[bit].value};
                    if((word & 0xffu) == static_cast<unsigned>(last - first))
                    {
                        touch_recent(entry);
                        return {nullptr, entry, bit, word};
                    }
                }
            }
            return {nullptr,nullptr};
        }
        [[nodiscard]] location locate(::std::uint64_t first,::std::uint64_t last) noexcept
        {
            if(auto const found{locate_indexed(first,last)}) { return found; }
            if(first < tree_first_ || last > tree_last_) { return {nullptr,nullptr}; }
            node* n{root_};
            while(n && first != n->value.first) { n=n->child[first > n->value.first]; }
            return {n && n->value.last==last ? &n->value : nullptr,nullptr};
        }
        [[nodiscard]] extent* exact(::std::uint64_t first,::std::uint64_t last) noexcept
        {
            auto const found{locate(first,last)};
            if(!found) { return nullptr; }
            if(found.tree_item_) { return found.tree_item_; }
            exact_scratch_ = unpack_slot(found.page_->number, found.bit_, found.slot_);
            return &exact_scratch_;
        }
        // Call-free leaf 1-granule release (never calls close_page; handles both
        // active parent==0 slots and unactivated reservations in place with zero register spills).
        [[nodiscard,gnu::always_inline]] bool try_release_one_granule_leaf(::std::uint64_t first,
            ::std::uint8_t input_tag, ::std::uint8_t* shadow_cell) noexcept
        {
            auto* const entry{lookup_page_touch(first / page_granules)};
            if(!entry) [[unlikely]] { return false; }
            auto const bit{static_cast<unsigned>(first % page_granules)};
            auto const mask{::std::uint64_t{1} << bit};
            auto const starts{entry->starts};
            if(!(starts & mask)) [[unlikely]] { return false; }
            auto const remaining{starts & ~mask};
            if(!remaining && entry->table && entry->table->warm_empty_pages >= max_warm_empty_pages) [[unlikely]] { return false; }
            auto const word{entry->slots[bit].value};
            if(word == pack_slot(0u, input_tag, 0u, true, false)) [[likely]]
            {
                if(*shadow_cell != input_tag) [[unlikely]] { return false; }
                *shadow_cell = 0u;
                entry->starts = remaining;
                if(!remaining && entry->table) [[unlikely]]
                {
                    --entry->table->nonempty_pages;
                    ++entry->table->warm_empty_pages;
                }
                return true;
            }
            if(word == pack_slot(0u, input_tag, 0u, false, false)) [[unlikely]]
            {
                if(*shadow_cell != 0u) [[unlikely]] { return false; }
                --reserved_count_;
                clear_page_reserved_bit(entry, mask);
                entry->reserved_colors[bit] = 0u;
                entry->starts = remaining;
                if(!remaining && entry->table) [[unlikely]]
                {
                    --entry->table->nonempty_pages;
                    ++entry->table->warm_empty_pages;
                }
                return true;
            }
            return false;
        }
        // Call-free leaf short (2..32 granules) release: validates compact slot word
        // and shadow slice directly without shadow_view or close_page.
        template<typename Tags>
        [[nodiscard,gnu::always_inline]] bool try_release_short_leaf(::std::uint64_t first,
            unsigned span_m1, ::std::uint8_t input_tag, Tags const& tags) noexcept
        {
            auto* const entry{lookup_page_touch(first / page_granules)};
            if(!entry) [[unlikely]] { return false; }
            auto const bit{static_cast<unsigned>(first % page_granules)};
            auto const mask{::std::uint64_t{1} << bit};
            auto const starts{entry->starts};
            if(!(starts & mask)) [[unlikely]] { return false; }
            auto const remaining{starts & ~mask};
            if(!remaining && entry->table && entry->table->warm_empty_pages >= max_warm_empty_pages) [[unlikely]] { return false; }
            auto const word{entry->slots[bit].value};
            if(word == pack_slot(span_m1, input_tag, 0u, true, false)) [[likely]]
            {
                if(!tags.matches(input_tag)) [[unlikely]] { return false; }
                tags.store(0u);
                entry->starts = remaining;
                auto const inv{~mask};
                entry->range_starts &= inv;
                if(entry->spill_starts & mask) [[unlikely]]
                {
                    entry->spill_starts &= inv;
                    --spill_count_;
                }
                if(!remaining && entry->table) [[unlikely]]
                {
                    --entry->table->nonempty_pages;
                    ++entry->table->warm_empty_pages;
                }
                return true;
            }
            if(word == pack_slot(span_m1, input_tag, 0u, false, false)) [[unlikely]]
            {
                if(!tags.matches(0u)) [[unlikely]] { return false; }
                --reserved_count_;
                auto const inv{~mask};
                entry->starts = remaining;
                entry->range_starts &= inv;
                if(entry->spill_starts & mask) [[unlikely]]
                {
                    entry->spill_starts &= inv;
                    --spill_count_;
                    note_spill_reserved_remove(entry);
                }
                clear_page_reserved_bit(entry, mask);
                ::std::fill_n(entry->reserved_colors + bit, span_m1 + 1u, 0u);
                if(!remaining && entry->table) [[unlikely]]
                {
                    --entry->table->nonempty_pages;
                    ++entry->table->warm_empty_pages;
                }
                return true;
            }
            return false;
        }
        // Call-free shared atomic 1-granule leaf release (never calls close_page).
        [[nodiscard,gnu::always_inline]] bool try_release_one_granule_atomic_leaf(::std::uint64_t first,
            ::std::uint8_t input_tag, ::std::atomic<::std::uint8_t>* shadow_cell) noexcept
        {
            auto* const entry{lookup_page(first / page_granules)};
            if(!entry) [[unlikely]] { return false; }
            auto const bit{static_cast<unsigned>(first % page_granules)};
            auto const mask{::std::uint64_t{1} << bit};
            auto const starts{entry->starts};
            if(!(starts & mask)) [[unlikely]] { return false; }
            auto const remaining{starts & ~mask};
            if(!remaining && entry->table && entry->table->warm_empty_pages >= max_warm_empty_pages) [[unlikely]] { return false; }
            auto const word{entry->slots[bit].value};
            if(word == pack_slot(0u, input_tag, 0u, true, false)) [[likely]]
            {
                if(shadow_cell->load(::std::memory_order_relaxed) != input_tag) [[unlikely]] { return false; }
                shadow_cell->store(0u, ::std::memory_order_relaxed);
                entry->starts = remaining;
                if(!remaining && entry->table) [[unlikely]]
                {
                    --entry->table->nonempty_pages;
                    ++entry->table->warm_empty_pages;
                }
                touch_recent(entry);
                return true;
            }
            if(word == pack_slot(0u, input_tag, 0u, false, false))
            {
                if(shadow_cell->load(::std::memory_order_relaxed) != 0u) [[unlikely]] { return false; }
                --reserved_count_;
                clear_page_reserved_bit(entry, mask);
                entry->reserved_colors[bit] = 0u;
                entry->starts = remaining;
                if(!remaining && entry->table) [[unlikely]]
                {
                    --entry->table->nonempty_pages;
                    ++entry->table->warm_empty_pages;
                }
                touch_recent(entry);
                return true;
            }
            return false;
        }
        // Call-free shared atomic short (2..32 granule) leaf release (never calls close_page).
        template<typename MatchSlice, typename StoreSlice>
        [[nodiscard,gnu::always_inline]] bool try_release_short_atomic_leaf(::std::uint64_t first,
            unsigned span_m1, ::std::uint8_t input_tag,
            MatchSlice&& match_slice, StoreSlice&& store_slice) noexcept
        {
            auto* const entry{lookup_page(first / page_granules)};
            if(!entry) [[unlikely]] { return false; }
            auto const bit{static_cast<unsigned>(first % page_granules)};
            auto const mask{::std::uint64_t{1} << bit};
            auto const starts{entry->starts};
            if(!(starts & mask)) [[unlikely]] { return false; }
            auto const remaining{starts & ~mask};
            if(!remaining && entry->table && entry->table->warm_empty_pages >= max_warm_empty_pages) [[unlikely]] { return false; }
            auto const word{entry->slots[bit].value};
            if(word == pack_slot(span_m1, input_tag, 0u, true, false)) [[likely]]
            {
                if(!match_slice(input_tag)) [[unlikely]] { return false; }
                store_slice(0u);
                entry->starts = remaining;
                auto const inv{~mask};
                entry->range_starts &= inv;
                if(entry->spill_starts & mask) [[unlikely]]
                {
                    entry->spill_starts &= inv;
                    --spill_count_;
                }
                if(!remaining && entry->table) [[unlikely]]
                {
                    --entry->table->nonempty_pages;
                    ++entry->table->warm_empty_pages;
                }
                touch_recent(entry);
                return true;
            }
            if(word == pack_slot(span_m1, input_tag, 0u, false, false))
            {
                if(!match_slice(0u)) [[unlikely]] { return false; }
                --reserved_count_;
                auto const inv{~mask};
                entry->starts = remaining;
                entry->range_starts &= inv;
                if(entry->spill_starts & mask) [[unlikely]]
                {
                    entry->spill_starts &= inv;
                    --spill_count_;
                    note_spill_reserved_remove(entry);
                }
                clear_page_reserved_bit(entry, mask);
                ::std::fill_n(entry->reserved_colors + bit, span_m1 + 1u, 0u);
                if(!remaining && entry->table) [[unlikely]]
                {
                    --entry->table->nonempty_pages;
                    ++entry->table->warm_empty_pages;
                }
                touch_recent(entry);
                return true;
            }
            return false;
        }
        // Single-granule direct release: validates indexed 1-granule slot & shadow
        // in one 32-bit word comparison and updates both in place.
        [[nodiscard,gnu::always_inline]] bool try_release_one_granule(::std::uint64_t first,
            ::std::uint8_t input_tag, ::std::uint8_t* shadow_cell, ::std::uint8_t& out_parent) noexcept
        {
            auto* const entry{lookup_page(first / page_granules)};
            if(!entry) [[unlikely]] { return false; }
            auto const bit{static_cast<unsigned>(first % page_granules)};
            auto const mask{::std::uint64_t{1} << bit};
            if(!(entry->starts & mask)) [[unlikely]] { return false; }
            auto const word{entry->slots[bit].value};
            if(word == pack_slot(0u, input_tag, 0u, true, false)) [[likely]]
            {
                if(*shadow_cell != input_tag) [[unlikely]] { return false; }
                *shadow_cell = 0u;
                entry->starts &= ~mask;
                if(!entry->starts) [[unlikely]] { on_page_became_empty(entry); }
                else { touch_recent(entry); }
                out_parent = 0u;
                return true;
            }
            if((word & 0xffu) != 0u || ((word >> 25u) & 1u) != 0u ||
               static_cast<::std::uint8_t>((word >> 8u) & 0xffu) != input_tag)
            { return false; }
            bool const active{((word >> 24u) & 1u) != 0u};
            auto const parent{static_cast<::std::uint8_t>((word >> 16u) & 0xffu)};
            if(*shadow_cell != (active ? input_tag : parent)) { return false; }
            if(active) { *shadow_cell = parent; }
            else
            {
                --reserved_count_;
                clear_page_reserved_bit(entry, mask);
                entry->reserved_colors[bit] = 0u;
            }
            entry->starts &= ~mask;
            if(!entry->starts) [[unlikely]] { on_page_became_empty(entry); }
            else { touch_recent(entry); }
            out_parent = parent;
            return true;
        }
        // Single-granule direct activate: validates indexed inactive 1-granule slot
        // & shadow in place and transitions it to active.
        [[nodiscard,gnu::always_inline]] bool try_activate_one_granule(::std::uint64_t first,
            ::std::uint8_t input_tag, ::std::uint8_t* shadow_cell) noexcept
        {
            auto* const entry{lookup_page_touch(first / page_granules)};
            if(!entry) [[unlikely]] { return false; }
            auto const bit{static_cast<unsigned>(first % page_granules)};
            auto const mask{::std::uint64_t{1} << bit};
            if(!(entry->starts & mask)) [[unlikely]] { return false; }
            auto const word{entry->slots[bit].value};
            if(word != pack_slot(0u, input_tag, 0u, false, false)) [[unlikely]] { return false; }
            if(*shadow_cell != 0u) [[unlikely]] { return false; }
            *shadow_cell = input_tag;
            entry->slots[bit].value = word | (UINT32_C(1) << 24u);
            --reserved_count_;
            clear_page_reserved_bit(entry, mask);
            entry->reserved_colors[bit] = 0u;
            return true;
        }
        // Shared atomic single-granule direct release & activate under exclusive tag lease.
        [[nodiscard,gnu::always_inline]] bool try_release_one_granule_atomic(::std::uint64_t first,
            ::std::uint8_t input_tag, ::std::atomic<::std::uint8_t>* shadow_cell, ::std::uint8_t& out_parent) noexcept
        {
            auto* const entry{lookup_page(first / page_granules)};
            if(!entry) [[unlikely]] { return false; }
            auto const bit{static_cast<unsigned>(first % page_granules)};
            auto const mask{::std::uint64_t{1} << bit};
            if(!(entry->starts & mask)) [[unlikely]] { return false; }
            auto const word{entry->slots[bit].value};
            if(word == pack_slot(0u, input_tag, 0u, true, false)) [[likely]]
            {
                if(shadow_cell->load(::std::memory_order_relaxed) != input_tag) [[unlikely]] { return false; }
                shadow_cell->store(0u, ::std::memory_order_relaxed);
                entry->starts &= ~mask;
                if(!entry->starts) [[unlikely]] { on_page_became_empty(entry); }
                else { touch_recent(entry); }
                out_parent = 0u;
                return true;
            }
            if((word & 0xffu) != 0u || ((word >> 25u) & 1u) != 0u ||
               static_cast<::std::uint8_t>((word >> 8u) & 0xffu) != input_tag)
            { return false; }
            bool const active{((word >> 24u) & 1u) != 0u};
            auto const parent{static_cast<::std::uint8_t>((word >> 16u) & 0xffu)};
            if(shadow_cell->load(::std::memory_order_relaxed) != (active ? input_tag : parent)) { return false; }
            if(active) { shadow_cell->store(parent, ::std::memory_order_relaxed); }
            else
            {
                --reserved_count_;
                clear_page_reserved_bit(entry, mask);
                entry->reserved_colors[bit] = 0u;
            }
            entry->starts &= ~mask;
            if(!entry->starts) [[unlikely]] { on_page_became_empty(entry); }
            else { touch_recent(entry); }
            out_parent = parent;
            return true;
        }
        [[nodiscard,gnu::always_inline]] bool try_activate_one_granule_atomic(::std::uint64_t first,
            ::std::uint8_t input_tag, ::std::atomic<::std::uint8_t>* shadow_cell) noexcept
        {
            auto* const entry{lookup_page(first / page_granules)};
            if(!entry) [[unlikely]] { return false; }
            auto const bit{static_cast<unsigned>(first % page_granules)};
            auto const mask{::std::uint64_t{1} << bit};
            if(!(entry->starts & mask)) [[unlikely]] { return false; }
            auto const word{entry->slots[bit].value};
            if((word & 0xffu) != 0u || ((word >> 24u) & 3u) != 0u ||
               static_cast<::std::uint8_t>((word >> 8u) & 0xffu) != input_tag)
            { return false; }
            auto const parent{static_cast<::std::uint8_t>((word >> 16u) & 0xffu)};
            if(shadow_cell->load(::std::memory_order_relaxed) != parent) { return false; }
            shadow_cell->store(input_tag, ::std::memory_order_relaxed);
            entry->slots[bit].value = word | (UINT32_C(1) << 24u);
            --reserved_count_;
            clear_page_reserved_bit(entry, mask);
            entry->reserved_colors[bit] = 0u;
            touch_recent(entry);
            return true;
        }
        // Call-free leaf short (2..32 granule) private & shared activate.
        template<typename Tags>
        [[nodiscard,gnu::always_inline]] bool try_activate_short_leaf(::std::uint64_t first,
            unsigned span_m1, ::std::uint8_t input_tag, Tags const& tags) noexcept
        {
            auto* const entry{lookup_page(first / page_granules)};
            if(!entry) [[unlikely]] { return false; }
            auto const bit{static_cast<unsigned>(first % page_granules)};
            auto const mask{::std::uint64_t{1} << bit};
            if(!(entry->starts & mask)) [[unlikely]] { return false; }
            auto const word{entry->slots[bit].value};
            if(word != pack_slot(span_m1, input_tag, 0u, false, false)) [[unlikely]] { return false; }
            if(!tags.matches(0u)) [[unlikely]] { return false; }
            tags.store(input_tag);
            entry->slots[bit].value = word | (UINT32_C(1) << 24u);
            --reserved_count_;
            if(entry->spill_starts & mask) [[unlikely]] { note_spill_reserved_remove(entry); }
            clear_page_reserved_bit(entry, mask);
            ::std::fill_n(entry->reserved_colors + bit, span_m1 + 1u, 0u);
            touch_recent(entry);
            return true;
        }
        template<typename MatchSlice, typename StoreSlice>
        [[nodiscard,gnu::always_inline]] bool try_activate_short_atomic_leaf(::std::uint64_t first,
            unsigned span_m1, ::std::uint8_t input_tag,
            MatchSlice&& match_slice, StoreSlice&& store_slice) noexcept
        {
            auto* const entry{lookup_page(first / page_granules)};
            if(!entry) [[unlikely]] { return false; }
            auto const bit{static_cast<unsigned>(first % page_granules)};
            auto const mask{::std::uint64_t{1} << bit};
            if(!(entry->starts & mask)) [[unlikely]] { return false; }
            auto const word{entry->slots[bit].value};
            if(word != pack_slot(span_m1, input_tag, 0u, false, false)) [[unlikely]] { return false; }
            if(!match_slice(0u)) [[unlikely]] { return false; }
            store_slice(input_tag);
            entry->slots[bit].value = word | (UINT32_C(1) << 24u);
            --reserved_count_;
            if(entry->spill_starts & mask) [[unlikely]] { note_spill_reserved_remove(entry); }
            clear_page_reserved_bit(entry, mask);
            ::std::fill_n(entry->reserved_colors + bit, span_m1 + 1u, 0u);
            touch_recent(entry);
            return true;
        }
        // The caller proves disjointness while holding the owner lease, before insertion.
        [[nodiscard]] bool add(extent value) noexcept
        {
            auto* item{pop_spare_node()};
            if(!item)
            {
                item = allocate<node>();
            }
            if(!item)
            {
                if(recent_page_ && recent_page_->table && recent_page_->table->spare)
                { drain_spares(recent_page_->table); }
                if(recent_page_ && recent_page_->table && recent_page_->table->warm_empty_pages)
                { drain_warm_empty_pages(recent_page_->table); }
                if(recent_page_ && !recent_page_->table && !recent_page_->starts)
                {
                    destroy(::std::exchange(recent_page_,nullptr));
                    recent_page2_=nullptr;
                    recent_page3_=nullptr;
                    recent_page4_=nullptr;
                }
                if(spare_table_)
                {
                    drain_spares(spare_table_);
                    destroy(::std::exchange(spare_table_,nullptr));
                }
                item=allocate<node>();
            }
            if(!item) { return false; }
            item->value=value;
            root_=insert(root_,item);
            if(!value.active) { ++reserved_count_; ++tree_reserved_count_; }
            if(value.first < tree_first_) { tree_first_=value.first; }
            if(tree_last_ < value.last) { tree_last_=value.last; }
            if(value.first <= tree_gap_last_ && tree_gap_first_ <= value.last)
            {
                tree_gap_first_=UINT64_MAX;
                tree_gap_last_=0;
            }
            return true;
        }
        // Specialized single-granule publication into a borrowed page.
        template<bool Active, bool Touch = true>
        [[gnu::always_inline]] void add_one_to_page_t(insertion_page target, ::std::uint64_t first,
                                                      ::std::uint8_t tag) noexcept
        {
            auto* const entry{target.entry_};
            auto const bit{static_cast<unsigned>(first % page_granules)};
            auto const start{::std::uint64_t{1} << bit};
            auto const prev_starts{entry->starts};
            entry->slots[bit].value = pack_slot(0u, tag, 0u, Active, false);
            entry->starts = prev_starts | start;
            if(!prev_starts && entry->table) [[unlikely]]
            {
                --entry->table->warm_empty_pages;
                ++entry->table->nonempty_pages;
            }
            if constexpr(!Active)
            {
                ++reserved_count_;
                mark_page_reserved_bit(entry, start);
                entry->reserved_colors[bit] = tag;
            }
            if constexpr(Touch) { touch_recent(entry); }
        }
        [[gnu::always_inline]] void add_one_to_page(insertion_page target, ::std::uint64_t first,
                                                    ::std::uint8_t tag, bool active) noexcept
        {
            if(active) { add_one_to_page_t<true>(target, first, tag); }
            else { add_one_to_page_t<false>(target, first, tag); }
        }
        // The caller proved that value fits the borrowed page (up to max_indexed_span)
        // and is disjoint, and still holds the same owner snapshot. Publication cannot allocate.
        template<bool Touch = true>
        [[gnu::always_inline]] void add_to_page_t(insertion_page target, extent value) noexcept
        {
            auto* entry{target.entry_};
            auto const bit{static_cast<unsigned>(value.first % page_granules)};
            auto const span_m1{static_cast<unsigned>(value.last - value.first)};
            entry->slots[bit].value = pack_slot(span_m1, value.tag, value.parent, value.active, value.permanent);
            auto const start{::std::uint64_t{1} << bit};
            auto const prev_starts{entry->starts};
            entry->starts = prev_starts | start;
            if(!prev_starts && entry->table) [[unlikely]]
            {
                --entry->table->warm_empty_pages;
                ++entry->table->nonempty_pages;
            }
            if(span_m1 != 0u)
            {
                entry->range_starts |= start;
                if(bit + span_m1 >= page_granules)
                {
                    entry->spill_starts |= start;
                    ++spill_count_;
                }
            }
            if(!value.active) [[unlikely]]
            {
                ++reserved_count_;
                if(bit + span_m1 >= page_granules) [[unlikely]] { note_spill_reserved_add(entry); }
                mark_page_reserved_bit(entry, start);
                if(span_m1 == 0u) { entry->reserved_colors[bit] = value.tag; }
                else { ::std::fill_n(entry->reserved_colors+bit, span_m1+1u, value.tag); }
            }
            if constexpr(Touch) { touch_recent(entry); }
        }
        [[gnu::always_inline]] void add_to_page(insertion_page target, extent value) noexcept
        { add_to_page_t<true>(target, value); }
        [[gnu::always_inline]] void activate(location found) noexcept
        {
            if(!found || found.active()) { return; }
            --reserved_count_;
            if(auto* entry=found.page_)
            {
                auto const bit{found.bit_};
                auto const span_m1{found.slot_ & 0xffu};
                auto const mask{::std::uint64_t{1} << bit};
                entry->slots[bit].value = found.slot_ | (UINT32_C(1) << 24u);
                clear_page_reserved_bit(entry, mask);
                if(entry->spill_starts & mask) [[unlikely]] { note_spill_reserved_remove(entry); }
                if(span_m1 == 0u) { entry->reserved_colors[bit] = 0u; }
                else { ::std::fill_n(entry->reserved_colors+bit, span_m1+1u, 0u); }
                return;
            }
            --tree_reserved_count_;
            found.tree_item_->active=true;
        }
        [[nodiscard,gnu::always_inline]] bool add_private(extent value, insertion_page hint=insertion_page{nullptr}) noexcept
        {
            if(value.last >= value.first && value.last - value.first < max_indexed_span)
            {
                auto const number{value.first/page_granules};
                auto* entry{hint.entry_ && hint.entry_->number == number ? hint.entry_ : lookup_page(number)};
                if(!entry) { entry=open_page(number); }
                if(entry)
                {
                    add_to_page(insertion_page{entry},value);
                    return true;
                }
            }
            return add(value);
        }
        // Host static-manifest commit and rollback. The caller holds the owner
        // write lease or owns an unpublished instance exclusively.
        [[nodiscard]] bool add_permanent(::std::uint64_t first, ::std::uint64_t last, ::std::uint8_t tag) noexcept
        {
            if(first > last || !tag) { return false; }
            bool overlap{};
            visit(first, last, [&](extent const&) noexcept { overlap = true; });
            return !overlap && add({first, last, tag, 0, true, true});
        }
        [[nodiscard]] bool remove_permanent(::std::uint64_t first, ::std::uint64_t last, ::std::uint8_t tag) noexcept
        {
            auto const found{locate(first,last)};
            if(!found || !found.permanent() || found.tag() != tag) { return false; }
            remove(found);
            return true;
        }
        [[gnu::always_inline]] void remove(location found) noexcept
        {
            if(!found) { return; }
            bool const was_reserved{!found.active()};
            if(was_reserved) [[unlikely]] { --reserved_count_; }
            if(auto* entry=found.page_)
            {
                auto const bit{found.bit_};
                auto const span_m1{found.slot_ & 0xffu};
                auto const mask{::std::uint64_t{1} << bit};
                auto const remaining{~mask};
                entry->starts &= remaining;
                if(span_m1 != 0u)
                {
                    entry->range_starts &= remaining;
                    if(entry->spill_starts & mask) [[unlikely]]
                    {
                        entry->spill_starts &= remaining;
                        --spill_count_;
                        if(was_reserved) { note_spill_reserved_remove(entry); }
                    }
                }
                if(was_reserved) [[unlikely]]
                {
                    clear_page_reserved_bit(entry, mask);
                    if(span_m1 == 0u) { entry->reserved_colors[bit] = 0u; }
                    else { ::std::fill_n(entry->reserved_colors+bit, span_m1+1u, 0u); }
                }
                if(!entry->starts) [[unlikely]] { on_page_became_empty(entry); }
                else { touch_recent(entry); }
                return;
            }
            if(was_reserved) [[unlikely]] { --tree_reserved_count_; }
            remove_tree(found.tree_item_->first, found.tree_item_->last);
        }
        void remove(extent const& owned) noexcept { remove(locate(owned.first,owned.last)); }

    private:
        void remove_tree(::std::uint64_t first, ::std::uint64_t last) noexcept
        {
            root_=erase(root_,first);
            if(first == tree_first_)
            {
                auto* n{root_};
                while(n && n->child[0]) { n=n->child[0]; }
                tree_first_=n ? n->value.first : UINT64_MAX;
            }
            if(last == tree_last_)
            {
                auto* n{root_};
                while(n && n->child[1]) { n=n->child[1]; }
                tree_last_=n ? n->value.last : 0;
            }
        }
    };
}
