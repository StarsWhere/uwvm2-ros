/** Field-checked native ROS 1 messages and ROS 2 CDR for pinned Kuka interfaces. */
#pragma once
#include "platform_module.h"
#include "platform_kuka_native.h"
#include "platform_agibot_cdr.h"
extern "C++" {
namespace uwvm2::imported::ros::scene::kuka
{
#include "platform_kuka_tables.inc"
    inline constexpr std::uint16_t kuka_by_profile[]{
#include "platform_kuka_profile_index.inc"
    };
    inline agibot::status convert(unsigned profile, unsigned type, agibot::direction direction,
            bool big, std::span<std::uint8_t const> input, std::span<std::uint8_t> output,
            std::size_t& required, bool finite=false, bool rmw_buffer=false) noexcept
    {
        required=0;
        using namespace platform_extensions;
        auto const it=std::lower_bound(std::begin(kuka_by_profile),std::end(kuka_by_profile),profile,
            [](std::uint16_t index,unsigned target){return kuka_profiles[index].id<target;});
        if(it==std::end(kuka_by_profile) || kuka_profiles[*it].id!=profile)return agibot::unsupported;
        if(auto native=kuka_native::convert(profile,type,direction,big,input,output,required,rmw_buffer,finite);native!=agibot::unsupported)return native;
        auto t=std::lower_bound(std::begin(ids),std::end(ids),type);
        if(t==std::end(ids) || *t!=type)return agibot::unsupported;
        return agibot::convert_plan(schemas[*it],members,static_cast<unsigned>(t-ids),direction,big,
            input,output,required,finite,rmw_buffer,kuka_profiles[*it].ros==1);
    }
}
}
