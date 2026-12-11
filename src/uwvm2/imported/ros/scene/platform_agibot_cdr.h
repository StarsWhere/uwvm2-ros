/** @file X2 AimDK CDR1 and the guest's unaligned little-endian record representation. */
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <span>

extern "C++" {
namespace uwvm2::imported::ros::scene::agibot
{
    struct field { std::uint16_t kind; std::int32_t count; std::uint32_t string_bound{}; };
    struct plan { std::uint16_t start, count; };
#include "platform_agibot_tables.inc"
    inline constexpr std::size_t max_frame = 32u * 1024u * 1024u;
    enum class direction { decode, encode };
    enum status : unsigned { ok=0, invalid=22, too_large=90, unsupported=95 };

    struct conversion
    {
        std::span<std::uint8_t const> input;
        std::span<std::uint8_t> output;
        std::size_t pos{}, written{};
        bool source_cdr{}, big{}, finite_command{};
        plan const* schema;
        bool rmw_buffer{};
        std::size_t estimate{};
        std::span<field const> members;
        bool ros1{};
        std::size_t work_budget{max_frame};

        bool align(std::size_t width) noexcept
        {
            if(ros1) return true;
            if(source_cdr)
            {
                auto padding = (0u-pos) & (width-1);
                if(padding > input.size()-pos) return false;
                pos += padding;
            }
            else
            {
                auto padding = (0u-written) & (width-1);
                if(padding > max_frame-written) return false;
                if(padding && written+padding <= output.size()) std::memset(output.data()+written,0,padding);
                written += padding;
            }
            return true;
        }
        bool transfer(std::size_t width, std::size_t count) noexcept
        {
            if(rmw_buffer)
            {
                estimate+=(0u-estimate)&(width-1);
                if(estimate>max_frame || count>(max_frame-estimate)/width)return false;
                estimate+=count*width;
            }
            if(!count) return true;
            if(!align(width) || count > (input.size()-pos)/width || count > (max_frame-written)/width) return false;
            auto size = count*width;
            if(written+size <= output.size())
            {
                auto* to = output.data()+written;
                auto const* from = input.data()+pos;
                if(!big || width==1) std::memcpy(to,from,size);
                else for(std::size_t i{}; i<size; i+=width)
                    for(std::size_t j{}; j<width; ++j) to[i+j] = from[i+width-1-j];
            }
            written += size;
            pos += size;
            return true;
        }
        bool size_word(std::uint32_t& count) noexcept
        {
            if(!transfer(4,1)) return false;
            count = 0;
            for(unsigned i{}; i<4; ++i)
                count |= std::uint32_t(input[pos-4+i]) << ((source_cdr && big ? 3-i : i)*8);
            return true;
        }
        bool units(unsigned kind, std::size_t count, unsigned depth, std::uint32_t string_bound=0) noexcept
        {
            auto const budget_cost{count ? count : std::size_t{1}};
            if(budget_cost > work_budget) return false;
            work_budget -= budget_cost;
            constexpr std::uint8_t widths[]{1,1,1,1,1,2,2,4,4,8,8,4,8};
            if(kind < std::size(widths))
            {
                auto at = pos;
                if(!transfer(widths[kind],count)) return false;
                if(kind==0)
                    for(auto byte:input.subspan(at,count)) if(byte>1) return false;
                if(finite_command && (kind==11 || kind==12))
                {
                    auto width=widths[kind];
                    auto values=input.subspan(pos-width*count,width*count);
                    for(std::size_t i{};i<count;++i)
                    {
                        auto scalar=values.subspan(i*width,width);
                        auto msb=scalar[big?0:width-1],next=scalar[big?1:width-2];
                        auto mask=kind==11?0x80u:0xf0u;
                        if((msb&0x7fu)==0x7fu && (next&mask)==mask)return false;
                    }
                }
                return true;
            }
            if(ros1 && kind>=primitive_count && schema[kind-primitive_count].start==UINT16_MAX) return true;
            if(count > input.size()-pos) return false;
            if(kind == primitive_count-1)
            {
                for(std::size_t i{}; i<count; ++i)
                {
                    std::uint32_t length{};
                    if(!size_word(length) || (string_bound && length>string_bound+unsigned(!ros1)) || !transfer(1,length) || (!ros1 && (!length || input[pos-1]!=0))) return false;
                }
                return true;
            }
            if(depth>=32) return false;
            auto row = schema[kind-primitive_count];
            if(!row.count) return false;
            if(ros1 && row.start==65535 && row.count==1) return true;
            for(std::size_t i{}; i<count; ++i)
                for(auto f:members.subspan(row.start,row.count))
                {
                    std::uint32_t n = f.count>0 ? static_cast<unsigned>(f.count) : 1u;
                    if(f.count<0 && (!size_word(n) || (f.count < -1 && n > static_cast<unsigned>(-1-f.count)))) return false;
                    if(!units(f.kind,n,depth+1,f.string_bound)) return false;
                }
            return true;
        }
    };

    /** Bytes are untrusted. Both spans must be disjoint. A short output reports
     * the exact size after validating the complete input. The host stages writes. */
    inline status convert_plan(plan const* schema, std::span<field const> members, unsigned index,
                               direction op, bool big_output, std::span<std::uint8_t const> source,
                               std::span<std::uint8_t> destination, std::size_t& required,
                               bool finite_command, bool rmw_buffer, bool ros1=false) noexcept
    {
        required=0;
        if(!schema[index].count) return unsupported;
        if(ros1 && (big_output || rmw_buffer)) return invalid;
        if(source.size()>max_frame) return too_large;
        bool decode = op==direction::decode;
        bool big=big_output;
        bool legacy_padding{};
        std::size_t prefix=decode || ros1 ? 0u : 4u;
        if(ros1) big=false;
        else if(decode)
        {
            if(source.size()<4 || source[0] || source[1]>1 || source[2] || source[3]>3) return invalid;
            big=source[1]==0;
            auto pad=source[3];
            legacy_padding=pad==0;
            if(pad>source.size()-4) return invalid;
            source=source.subspan(4,source.size()-4-pad);
        }
        else
        {
            if(destination.size()>=4)
            {
                destination[0]=0;destination[1]=big?0:1;destination[2]=0;destination[3]=0;
                destination=destination.subspan(4);
            }
            else destination={};
        }
        conversion walk{source,destination,0,0,decode,big,finite_command,schema,decode&&rmw_buffer,0,members,ros1};
        if(!walk.units(index+primitive_count,1,0)) return invalid;
        if(walk.pos!=source.size())
        {
            // rmw_fastrtps can round its serialized ROS sample to four bytes
            // without setting encapsulation options. Accept only that exact suffix.
            auto tail=source.subspan(walk.pos);
            auto estimated=walk.rmw_buffer && (source.size()==walk.estimate || source.size()==((walk.estimate+3u)&~std::size_t{3}));
            if(!legacy_padding || (!estimated && (tail.size()!=((0u-walk.pos)&3u) ||
               std::any_of(tail.begin(),tail.end(),[](auto b){return b!=0;}))))return invalid;
        }
        if(walk.written>max_frame-prefix) return too_large;
        required=prefix+walk.written;
        return walk.written<=destination.size() ? ok : too_large;
    }
    inline status convert(unsigned version, std::uint32_t type, direction op, bool big_output,
                          std::span<std::uint8_t const> source, std::span<std::uint8_t> destination,
                          std::size_t& required, bool finite_command=false, bool rmw_buffer=false) noexcept
    {
        required=0;
        auto v=std::find(std::begin(versions),std::end(versions),version);
        auto t=std::lower_bound(std::begin(ids),std::end(ids),type);
        if(v==std::end(versions) || t==std::end(ids) || *t!=type) return unsupported;
        auto schema=releases[v-versions];
        return convert_plan(schema,fields,static_cast<unsigned>(t-ids),op,big_output,source,destination,
                            required,finite_command,rmw_buffer);
    }

}
}
