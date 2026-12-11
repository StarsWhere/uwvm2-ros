/** Validate the selected RDK command before exposing its bytes to the device attachment. */
#pragma once
#include <bit>
#include "platform_agibot_cdr.h"
extern "C++" {
namespace uwvm2::imported::ros::scene::flexiv
{
    struct rt_layout
    {
        unsigned type;
        unsigned char profile, mode, outer, group_mask, fields;
    };
    inline constexpr rt_layout rt_layouts[]{
#include "platform_flexiv_rt.inc"
    };

    struct rt_reader
    {
        std::span<std::uint8_t const> bytes;
        std::size_t offset{};
        bool aligned{}, big{};

        bool scalar(unsigned width, std::uint64_t& value) noexcept
        {
            auto start=offset+(aligned ? (0u-offset)&(width-1u) : 0u);
            if(start>bytes.size() || width>bytes.size()-start) return false;
            value=0;
            for(unsigned i{}; i<width; ++i)
                value |= std::uint64_t(bytes[start+(big ? width-1-i : i)]) << (i*8);
            offset=start+width;
            return true;
        }
        bool number(double& result) noexcept
        {
            std::uint64_t bits{};
            if(!scalar(8,bits) || ((bits>>52)&0x7ffu)==0x7ffu) return false;
            result=std::bit_cast<double>(bits);
            return true;
        }
        bool vector(unsigned& expected) noexcept
        {
            std::uint64_t count{};
            if(!scalar(4,count) || !count || count>64 || (expected && count!=expected)) return false;
            expected=static_cast<unsigned>(count);
            double value{};
            for(unsigned i{}; i<count; ++i) if(!number(value)) return false;
            return true;
        }
        bool command(rt_layout const& layout,unsigned& seen) noexcept
        {
            std::uint64_t group{};
            if(!scalar(4,group)) return false;
            if(group>5 || !(layout.group_mask & (1u<<group))) return false;
            auto mask=1u<<group;
            if(seen&mask) return false;
            seen|=mask;
            unsigned axes{};
            if(layout.mode==1) return vector(axes) && vector(axes) && vector(axes);
            if(layout.mode==2)
            {
                std::uint64_t flag{};
                if(!vector(axes) || !scalar(1,flag) || flag>1 || !scalar(1,flag) || flag>1) return false;
                double scale{};
                return layout.fields==4 || (number(scale) && scale>=0 && scale<=100);
            }
            double norm{},value{};
            for(unsigned i{}; i<7; ++i)
            {
                if(!number(value)) return false;
                if(i>=3) norm+=value*value;
            }
            if(norm<0.999 || norm>1.001) return false;
            for(unsigned i{}; i<(layout.fields-2u)*6u; ++i) if(!number(value)) return false;
            return true;
        }
    };
    inline bool valid_rt(unsigned profile,unsigned type,agibot::direction direction,bool ros1,
                         std::span<std::uint8_t const> input) noexcept
    {
        auto row=std::lower_bound(std::begin(rt_layouts),std::end(rt_layouts),type,
                     [](rt_layout const& r,unsigned id){return r.type<id;});
        for(; row!=std::end(rt_layouts) && row->type==type; ++row)
        {
            if(row->profile!=profile) continue;
            bool cdr=direction==agibot::direction::decode && !ros1;
            if(cdr && (input.size()<4 || input[0] || input[1]>1 || input[2] || input[3]>3 || input[3]>input.size()-4)) return false;
            rt_reader cursor{cdr ? input.subspan(4,input.size()-4-input[3]) : input,0,cdr,cdr && input[1]==0};
            std::uint64_t count{1};
            if(row->outer && (!cursor.scalar(4,count) || !count || count>3)) return false;
            unsigned seen{};
            for(unsigned n{}; n<count; ++n) if(!cursor.command(*row,seen)) return false;
            return !(seen&4u) || count==1;
        }
        return true;
    }
}
}
