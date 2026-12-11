/** Field-checked native ROS 1 messages and ROS 2 CDR for pinned Kinova interfaces. */
#pragma once
#include "platform_module.h"
#include "platform_kinova_cyclic.h"
#include "platform_agibot_cdr.h"
extern "C++" {
namespace uwvm2::imported::ros::scene::kinova
{
#include "platform_kinova_tables.inc"
    inline constexpr std::uint16_t kinova_by_profile[]{
#include "platform_kinova_profile_index.inc"
    };
    inline agibot::status convert(unsigned profile, unsigned type, agibot::direction direction,
            bool big, std::span<std::uint8_t const> input, std::span<std::uint8_t> output,
            std::size_t& required, bool finite=false, bool rmw_buffer=false) noexcept
    {
        required=0;
        auto t=std::lower_bound(std::begin(ids),std::end(ids),type);
        if(t==std::end(ids) || *t!=type)return agibot::unsupported;
        using namespace platform_extensions;
        auto const it=std::lower_bound(std::begin(kinova_by_profile),std::end(kinova_by_profile),profile,
            [](std::uint16_t index,unsigned target){return kinova_profiles[index].id<target;});
        if(it==std::end(kinova_by_profile) || kinova_profiles[*it].id!=profile)return agibot::unsupported;
        if(auto definition=cyclic::lookup(profile,type); definition!=nullptr)
            return big || rmw_buffer ? agibot::invalid : cyclic::convert(*definition,direction,input,output,required,finite);
        return agibot::convert_plan(schemas[*it],members,static_cast<unsigned>(t-ids),direction,big,
            input,output,required,finite,rmw_buffer,kinova_profiles[*it].ros==1);
    }
}
}
