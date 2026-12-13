/** @file
 * @brief Small compiled registry for native ROS serialized Bool/String recordings.
 * @details This registry validates original ROS payload bytes, not the scene's
 * canonical communication carriers. ROS1 uses its little-endian serialization;
 * ROS2 accepts plain CDR big/little endian encapsulation with zero options.
 * Unknown CDR representations, extension tails and malformed length prefixes
 * are refused. ROS1 string content preserves embedded NULs; ROS2 strings need
 * one terminal NUL and reject embedded NULs, matching the qualified Fast-CDR
 * std::string serializer. Content is never normalized or interpreted as a path.
 *
 * These four compiled schemas are explicit initial deployment choices, not a
 * generic IDL implementation or an assertion of all-package portability.
 * Additional trusted generated validators use recording::codec and must carry
 * the exact native schema identity/encoding/definition digest. No guest can
 * provide a validator address, plugin or arbitrary shared-library path.
 */
#pragma once
#include "recording_configuration.h"
#include <bit>
#include <cstring>

namespace uwvm2::imported::ros::scene::recording::codecs
{
    inline std::uint32_t length(wire::bytes input,bool little)noexcept
    {
        if constexpr(std::endian::native==std::endian::little)
        {
            std::uint32_t value{};
            std::memcpy(&value,input.data(),4u);
            return little?value:std::byteswap(value);
        }
        std::uint32_t value{};
        for(unsigned i{};i<4;++i)value|=static_cast<std::uint32_t>(input[i])<<(8*(little?i:3-i));
        return value;
    }
    inline bool ros1_boolean(wire::bytes value)noexcept
    {return value.size()==1&&value[0]<=1;}
    inline bool ros1_string(wire::bytes value)noexcept
    {return value.size()>=4&&length(value,true)==value.size()-4;}
    /** @brief Accept only complete plain CDR encapsulation with explicitly known options. */
    inline bool encapsulation(wire::bytes value)noexcept
    {return value.size()>=4&&!value[0]&&value[1]<=1&&!value[2]&&!value[3];}
    inline bool ros2_boolean(wire::bytes value)noexcept
    {return value.size()==5&&encapsulation(value)&&value[4]<=1;}
    inline bool ros2_string(wire::bytes value)noexcept
    {return value.size()>=9&&encapsulation(value)&&length(value.subspan(4),value[1]!=0)==value.size()-8&&!value.back()&&
        !std::memchr(value.data()+8,0,value.size()-9);}
    inline std::uint64_t u64_at(wire::bytes input,std::size_t off,bool little)noexcept
    {
        if constexpr(std::endian::native==std::endian::little)
        {
            std::uint64_t v{};
            std::memcpy(&v,input.data()+off,8u);
            return little?v:std::byteswap(v);
        }
        std::uint64_t v{};for(unsigned i{};i<8;++i)v|=static_cast<std::uint64_t>(input[off+i])<<(8*(little?i:7-i));return v;
    }
    inline bool finite_f64_span(wire::bytes input,std::size_t off,std::size_t count,bool little)noexcept
    {
        if(off>input.size()||count>(input.size()-off)/8)return false;
        for(std::size_t i{};i<count;++i){auto bits=u64_at(input,off+i*8,little);if(((bits&UINT64_C(0x7ff0000000000000))==UINT64_C(0x7ff0000000000000)))return false;}
        return true;
    }
    inline bool ros1_i32(wire::bytes v)noexcept{return v.size()==4;}
    inline bool ros2_i32(wire::bytes v)noexcept{return v.size()==8&&encapsulation(v);}
    inline bool ros1_i64(wire::bytes v)noexcept{return v.size()==8;}
    inline bool ros2_i64(wire::bytes v)noexcept{return v.size()==12&&encapsulation(v);}
    inline bool ros1_f64(wire::bytes v)noexcept{return v.size()==8&&finite_f64_span(v,0,1,true);}
    inline bool ros2_f64(wire::bytes v)noexcept{return v.size()==12&&encapsulation(v)&&finite_f64_span(v,4,1,v[1]!=0);}
    inline bool ros1_time(wire::bytes v)noexcept{return v.size()==8&&length(v.subspan(4),true)<1000000000u;}
    inline bool ros2_time(wire::bytes v)noexcept{return v.size()==12&&encapsulation(v)&&length(v.subspan(8),v[1]!=0)<1000000000u;}
    inline bool ros1_header(wire::bytes v)noexcept{return v.size()>=16&&length(v.subspan(8),true)<1000000000u&&length(v.subspan(12),true)==v.size()-16;}
    inline bool ros2_header(wire::bytes v)noexcept
    {return v.size()>=17&&encapsulation(v)&&length(v.subspan(8),v[1]!=0)<1000000000u&&length(v.subspan(12),v[1]!=0)==v.size()-16&&!v.back()&&!std::memchr(v.data()+16,0,v.size()-17);}
    inline bool ros1_twist(wire::bytes v)noexcept{return v.size()==48&&finite_f64_span(v,0,6,true);}
    inline bool ros2_twist(wire::bytes v)noexcept{return v.size()==52&&encapsulation(v)&&finite_f64_span(v,4,6,v[1]!=0);}
    inline bool ros1_vector3(wire::bytes v)noexcept{return v.size()==24&&finite_f64_span(v,0,3,true);}
    inline bool ros2_vector3(wire::bytes v)noexcept{return v.size()==28&&encapsulation(v)&&finite_f64_span(v,4,3,v[1]!=0);}
    inline bool ros1_quaternion(wire::bytes v)noexcept{return v.size()==32&&finite_f64_span(v,0,4,true);}
    inline bool ros2_quaternion(wire::bytes v)noexcept{return v.size()==36&&encapsulation(v)&&finite_f64_span(v,4,4,v[1]!=0);}
    inline bool ros1_pose(wire::bytes v)noexcept{return v.size()==56&&finite_f64_span(v,0,7,true);}
    inline bool ros2_pose(wire::bytes v)noexcept{return v.size()==60&&encapsulation(v)&&finite_f64_span(v,4,7,v[1]!=0);}
    /** @brief Build fixed metadata without allocation; schema bytes and all validators are compiled. */
    inline std::array<codec,24> registry()noexcept
    {
        auto boolean=buffers::hash(mcap::raw("bool data\n")),string=buffers::hash(mcap::raw("string data\n"));
        auto i32s=buffers::hash(mcap::raw("int32 data\n")),i64s=buffers::hash(mcap::raw("int64 data\n")),f64s=buffers::hash(mcap::raw("float64 data\n"));
        auto times1=buffers::hash(mcap::raw("time data\n")),times2=buffers::hash(mcap::raw("int32 sec\nuint32 nanosec\n"));
        auto clocks1=buffers::hash(mcap::raw("time clock\n")),clocks2=buffers::hash(mcap::raw("builtin_interfaces/Time clock\n"));
        auto hdr1=buffers::hash(mcap::raw("uint32 seq\ntime stamp\nstring frame_id\n")),hdr2=buffers::hash(mcap::raw("builtin_interfaces/Time stamp\nstring frame_id\n"));
        auto vec3=buffers::hash(mcap::raw("float64 x\nfloat64 y\nfloat64 z\n")),quat=buffers::hash(mcap::raw("float64 x\nfloat64 y\nfloat64 z\nfloat64 w\n"));
        auto pose=buffers::hash(mcap::raw("geometry_msgs/Point position\ngeometry_msgs/Quaternion orientation\n"));
        auto twist=buffers::hash(mcap::raw("geometry_msgs/Vector3 linear\ngeometry_msgs/Vector3 angular\n"));
        return {codec{"ros1-std-bool","ros1","std_msgs/Bool","ros1msg","ros1",boolean,ros1_boolean},
                codec{"ros1-std-string","ros1","std_msgs/String","ros1msg","ros1",string,ros1_string},
                codec{"ros2-std-bool","ros2","std_msgs/msg/Bool","ros2msg","cdr",boolean,ros2_boolean},
                codec{"ros2-std-string","ros2","std_msgs/msg/String","ros2msg","cdr",string,ros2_string},
                codec{"ros1-std-int32","ros1","std_msgs/Int32","ros1msg","ros1",i32s,ros1_i32},
                codec{"ros2-std-int32","ros2","std_msgs/msg/Int32","ros2msg","cdr",i32s,ros2_i32},
                codec{"ros1-std-int64","ros1","std_msgs/Int64","ros1msg","ros1",i64s,ros1_i64},
                codec{"ros2-std-int64","ros2","std_msgs/msg/Int64","ros2msg","cdr",i64s,ros2_i64},
                codec{"ros1-std-float64","ros1","std_msgs/Float64","ros1msg","ros1",f64s,ros1_f64},
                codec{"ros2-std-float64","ros2","std_msgs/msg/Float64","ros2msg","cdr",f64s,ros2_f64},
                codec{"ros1-std-time","ros1","std_msgs/Time","ros1msg","ros1",times1,ros1_time},
                codec{"ros2-builtin-time","ros2","builtin_interfaces/msg/Time","ros2msg","cdr",times2,ros2_time},
                codec{"ros1-rosgraph-clock","ros1","rosgraph_msgs/Clock","ros1msg","ros1",clocks1,ros1_time},
                codec{"ros2-rosgraph-clock","ros2","rosgraph_msgs/msg/Clock","ros2msg","cdr",clocks2,ros2_time},
                codec{"ros1-std-header","ros1","std_msgs/Header","ros1msg","ros1",hdr1,ros1_header},
                codec{"ros2-std-header","ros2","std_msgs/msg/Header","ros2msg","cdr",hdr2,ros2_header},
                codec{"ros1-geometry-vector3","ros1","geometry_msgs/Vector3","ros1msg","ros1",vec3,ros1_vector3},
                codec{"ros2-geometry-vector3","ros2","geometry_msgs/msg/Vector3","ros2msg","cdr",vec3,ros2_vector3},
                codec{"ros1-geometry-quaternion","ros1","geometry_msgs/Quaternion","ros1msg","ros1",quat,ros1_quaternion},
                codec{"ros2-geometry-quaternion","ros2","geometry_msgs/msg/Quaternion","ros2msg","cdr",quat,ros2_quaternion},
                codec{"ros1-geometry-pose","ros1","geometry_msgs/Pose","ros1msg","ros1",pose,ros1_pose},
                codec{"ros2-geometry-pose","ros2","geometry_msgs/msg/Pose","ros2msg","cdr",pose,ros2_pose},
                codec{"ros1-geometry-twist","ros1","geometry_msgs/Twist","ros1msg","ros1",twist,ros1_twist},
                codec{"ros2-geometry-twist","ros2","geometry_msgs/msg/Twist","ros2msg","cdr",twist,ros2_twist}};
    }
}
