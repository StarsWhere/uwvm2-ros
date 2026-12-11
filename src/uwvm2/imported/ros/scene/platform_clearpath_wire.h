/** Field-checked native ROS 1 messages and ROS 2 CDR for pinned Clearpath interfaces. */
#pragma once
#include "platform_module.h"
#include "platform_agibot_cdr.h"
extern "C++" {
namespace uwvm2::imported::ros::scene::clearpath
{
#include "platform_clearpath_tables.inc"
    inline agibot::status convert(unsigned profile, unsigned type, agibot::direction direction,
            bool big, std::span<std::uint8_t const> input, std::span<std::uint8_t> output,
            std::size_t& required, bool finite=false, bool rmw_buffer=false) noexcept
    {
        required=0;
        auto t=std::lower_bound(std::begin(ids),std::end(ids),type);
        if(t==std::end(ids) || *t!=type)return agibot::unsupported;
        using namespace platform_extensions;
        for(std::size_t i{}; i<std::size(clearpath_profiles); ++i)
            if(clearpath_profiles[i].id==profile)
                return agibot::convert_plan(schemas[i],members,static_cast<unsigned>(t-ids),direction,big,
                    input,output,required,finite,rmw_buffer,clearpath_profiles[i].ros==1);
        return agibot::unsupported;
    }
}
}
