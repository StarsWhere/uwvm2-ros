/** Field-checked native ROS 1 messages and ROS 2 CDR for pinned HelloRobot interfaces. */
#pragma once
#include "platform_module.h"
#include "platform_hello_robot_serial.h"
#include "platform_agibot_cdr.h"
extern "C++" {
namespace uwvm2::imported::ros::scene::hello_robot
{
#include "platform_hello_robot_tables.inc"
    inline constexpr std::uint16_t hello_robot_by_profile[]{
#include "platform_hello_robot_profile_index.inc"
    };
    inline agibot::status convert(unsigned profile, unsigned type, agibot::direction direction,
            bool big, std::span<std::uint8_t const> input, std::span<std::uint8_t> output,
            std::size_t& required, bool finite=false, bool rmw_buffer=false) noexcept
    {
        required=0;
        auto t=std::lower_bound(std::begin(ids),std::end(ids),type);
        if(t==std::end(ids) || *t!=type)return agibot::unsupported;
        using namespace platform_extensions;
        auto const it=std::lower_bound(std::begin(hello_robot_by_profile),std::end(hello_robot_by_profile),profile,
            [](std::uint16_t index,unsigned target){return hello_robot_profiles[index].id<target;});
        if(it==std::end(hello_robot_by_profile) || hello_robot_profiles[*it].id!=profile)return agibot::unsupported;
        if(type==0x23e6d98fu)
            return big || rmw_buffer ? agibot::invalid : serial_frame(direction,input,output,required);
        return agibot::convert_plan(schemas[*it],members,static_cast<unsigned>(t-ids),direction,big,
            input,output,required,finite,rmw_buffer,hello_robot_profiles[*it].ros==1);
    }
}
}
