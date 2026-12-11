/** Field-checked native ROS 1 messages and ROS 2 CDR for pinned Flexiv interfaces. */
#pragma once
#include "platform_module.h"
#include "platform_flexiv_rt.h"
extern "C++" {
namespace uwvm2::imported::ros::scene::flexiv
{
#include "platform_flexiv_tables.inc"
    inline agibot::status convert(unsigned profile, unsigned type, agibot::direction direction,
            bool big, std::span<std::uint8_t const> input, std::span<std::uint8_t> output,
            std::size_t& required, bool finite=false, bool rmw_buffer=false) noexcept
    {
        required=0;
        auto t=std::lower_bound(std::begin(ids),std::end(ids),type);
        if(t==std::end(ids) || *t!=type)return agibot::unsupported;
        using namespace platform_extensions;
        for(std::size_t i{}; i<std::size(flexiv_profiles); ++i)
            if(flexiv_profiles[i].id==profile)
            {
                if(!valid_rt(i,type,direction,flexiv_profiles[i].ros==1,input)) return agibot::invalid;
                return agibot::convert_plan(schemas[i],members,static_cast<unsigned>(t-ids),direction,big,
                    input,output,required,finite,rmw_buffer,flexiv_profiles[i].ros==1);
            }
        return agibot::unsupported;
    }
}
}
