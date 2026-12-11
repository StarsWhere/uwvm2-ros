/** Field-checked native ROS 1 messages and ROS 2 CDR for pinned Franka interfaces. */
#pragma once
#include <bit>
#include "platform_module.h"
#include "platform_agibot_cdr.h"
extern "C++" {
namespace uwvm2::imported::ros::scene::franka
{
#include "platform_franka_tables.inc"
    inline constexpr unsigned profile_order[]{
#include "platform_franka_profile_index.inc"
    };
    inline unsigned geometry(unsigned profile,unsigned type) noexcept
    {
        switch(type) {
#include "platform_franka_geometry.inc"
            default: return 0;
        }
    }
    // FCI sends homogeneous transforms by columns. The optional elbow is either
    // absent (two zeroes) or contains a joint angle and a direction of -1 or +1.
    inline bool valid_geometry(unsigned shape, std::span<std::uint8_t const> cdr) noexcept
    {
        if(!shape) return true;
        const unsigned count=(shape&1u) ? 16 : 6;
        if(cdr.size()<4+8*(count+((shape&2u)?2:0))) return false;
        auto scalar=[&](unsigned i) noexcept {
            std::uint64_t bits{};
            auto bytes=cdr.subspan(4+8*i,8);
            for(unsigned j{};j<8;++j) bits|=std::uint64_t(bytes[cdr[1]?j:7-j])<<(j*8);
            return std::bit_cast<double>(bits);
        };
        if(shape&2u) {
            const double angle=scalar(count),sign=scalar(count+1);
            if(sign!=1 && sign!=-1 && (sign!=0 || angle!=0)) return false;
        }
        if(!(shape&1u)) return true;
        if(scalar(3)!=0 || scalar(7)!=0 || scalar(11)!=0 || scalar(15)!=1) return false;
        constexpr double lo=(1.-1.e-5)*(1.-1.e-5), hi=(1.+1.e-5)*(1.+1.e-5);
        for(unsigned i{};i<3;++i) {
            double row{},column{};
            for(unsigned j{};j<3;++j) {
                const double a=scalar(4*i+j),b=scalar(4*j+i);
                row+=a*a;column+=b*b;
            }
            if(!(row>=lo && row<=hi && column>=lo && column<=hi)) return false;
        }
        return true;
    }
    inline agibot::status convert(unsigned profile, unsigned type, agibot::direction direction,
            bool big, std::span<std::uint8_t const> input, std::span<std::uint8_t> output,
            std::size_t& required, bool finite=false, bool rmw_buffer=false) noexcept
    {
        required=0;
        auto t=std::lower_bound(std::begin(ids),std::end(ids),type);
        if(t==std::end(ids) || *t!=type)return agibot::unsupported;
        using namespace platform_extensions;
        auto it=std::lower_bound(std::begin(profile_order),std::end(profile_order),profile,
            [](unsigned i,unsigned value){return franka_profiles[i].id<value;});
        if(it!=std::end(profile_order) && franka_profiles[*it].id==profile) {
            if(finite && direction==agibot::direction::decode && !valid_geometry(geometry(profile,type),input))
                return agibot::invalid;
            return agibot::convert_plan(schemas[*it],members,static_cast<unsigned>(t-ids),direction,big,
                input,output,required,finite,rmw_buffer,franka_profiles[*it].ros==1);
        }
        return agibot::unsupported;
    }
}
}
