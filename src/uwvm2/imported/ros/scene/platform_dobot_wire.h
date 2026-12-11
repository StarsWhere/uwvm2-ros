/** Field-checked native ROS 1 messages and ROS 2 CDR for pinned Dobot interfaces. */
#pragma once
#include "platform_module.h"
#include "platform_agibot_cdr.h"
extern "C++" {
namespace uwvm2::imported::ros::scene::dobot
{
#include "platform_dobot_tables.inc"
    inline agibot::status convert(unsigned profile, unsigned type, agibot::direction direction,
            bool big, std::span<std::uint8_t const> input, std::span<std::uint8_t> output,
            std::size_t& required, bool finite=false, bool rmw_buffer=false) noexcept
    {
        required=0;
        auto t=std::lower_bound(std::begin(ids),std::end(ids),type);
        if(t==std::end(ids) || *t!=type)return agibot::unsupported;
        if(type==0x5788310bu)
        {
            // All three layouts place the 64-bit synchronization marker at byte 48.
            if(input.size()!=1440 || input[0]!=0xa0 || input[1]!=0x05) return agibot::invalid;
            if(profile==0x375a8eb9u)
                for(unsigned b=2;b<8;++b) if(input[b])return agibot::invalid;
            constexpr std::uint8_t marker[]{0xef,0xcd,0xab,0x89,0x67,0x45,0x23,0x01};
            if(!std::equal(std::begin(marker),std::end(marker),input.begin()+48))return agibot::invalid;
        }
        using namespace platform_extensions;
        for(std::size_t i{}; i<std::size(dobot_profiles); ++i)
            if(dobot_profiles[i].id==profile)
                return agibot::convert_plan(schemas[i],members,static_cast<unsigned>(t-ids),direction,big,
                    input,output,required,finite,rmw_buffer,dobot_profiles[i].ros==1);
        return agibot::unsupported;
    }
}
}
