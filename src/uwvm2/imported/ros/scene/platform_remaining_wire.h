/** @file @brief Field-checked wire codecs and verified route contracts for remaining WROS platforms. */
#pragma once
#include "platform_module.h"
#include "platform_agibot_cdr.h"
#include "schema_contract.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <span>
extern "C++" {
namespace uwvm2::imported::ros::scene::remaining_platforms
{
    inline constexpr agibot::field members[]{
        {11,3,0},
        {11,4,0},
        {11,7,0},
        {4,0,0},
        {8,0,0},
        {7,0,0},
        {8,0,0},
        {8,0,0},
        {4,0,0},
        {6,0,0},
        {8,0,0},
        {5,6,0},
        {8,0,0},
        {8,0,0},
        {8,3,0},
        {13,0,0},
        {12,0,0},
        {13,0,0},
        {7,0,0},
        {8,0,0},
        {13,0,0},
        {8,0,0},
        {8,0,0},
        {10,0,0},
        {4,0,0},
        {8,-1,0},
        {7,0,0},
        {8,0,0},
        {3,0,0},
        {11,0,0},
        {6,-1,0},
        {4,0,0},
        {8,3,0},
        {13,0,0},
        {4,0,0},
        {11,3,0},
        {4,2,0},
        {0,0,0},
        {7,2,0},
        {11,0,0},
        {12,4,0},
        {8,2,0},
        {7,0,0},
        {8,0,0},
        {13,-1,0},
        {7,-1,0},
        {7,0,0},
        {8,0,0},
        {13,0,0},
        {7,0,0},
        {8,0,0},
        {13,0,0},
        {12,7,0},
        {13,0,0},
        {11,0,0},
        {13,0,0},
        {7,2,0},
        {11,2,0},
        {4,4,0},
        {7,0,0},
        {6,0,0},
        {3,4,0},
        {6,15,0},
        {11,13,0},
        {3,0,0},
        {8,0,0},
        {11,0,0},
        {3,0,0},
        {3,0,0},
        {13,0,0},
        {13,0,0},
        {8,0,0},
        {13,0,0},
        {7,2,0},
        {8,0,0},
    };
    inline constexpr agibot::plan schemas[]{
        {0,1},
        {1,1},
        {2,1},
        {3,11},
        {14,4},
        {18,6},
        {24,2},
        {26,2},
        {28,2},
        {30,2},
        {32,8},
        {40,1},
        {41,1},
        {42,2},
        {44,2},
        {46,10},
        {56,2},
        {58,5},
        {63,2},
        {65,2},
        {67,1},
        {68,1},
        {69,2},
        {71,4},
    };
    inline agibot::status packed_copy(std::span<std::uint8_t const> input, std::span<std::uint8_t> output,
        std::size_t expected, std::size_t& required, bool big, bool rmw_buffer, bool check_f32_finite) noexcept
    {
        required = 0;
        if(big || rmw_buffer || input.size() != expected) return agibot::invalid;
        if(check_f32_finite)
        {
            for(std::size_t i{}; i < expected; i += 4)
                if((input[i+3] & 0x7fu) == 0x7fu && (input[i+2] & 0x80u) == 0x80u) return agibot::invalid;
        }
        required = expected;
        if(output.size() < expected) return agibot::too_large;
        if(expected) std::memcpy(output.data(), input.data(), expected);
        return agibot::ok;
    }
    inline agibot::status convert(platform_extensions::platform_id platform, unsigned profile, std::uint32_t type,
        agibot::direction direction, bool big, std::span<std::uint8_t const> input, std::span<std::uint8_t> output,
        std::size_t& required, bool finite=false, bool rmw_buffer=false) noexcept
    {
        required = 0;
        using namespace platform_extensions;
        switch(platform)
        {
        case platform_id::abb:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : abb_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0xd47733cdu)
            {
                return agibot::convert_plan(schemas, members, 0u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            if(type == 2u || type == 0x4e4b5318u)
            {
                return agibot::convert_plan(schemas, members, 1u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            if(type == 3u || type == 0x1fa65178u)
            {
                return agibot::convert_plan(schemas, members, 2u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::leju:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : leju_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0x9fc36c10u)
            {
                return agibot::convert_plan(schemas, members, 3u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::limx:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : limx_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0x07d79b60u)
            {
                return agibot::convert_plan(schemas, members, 4u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::nvidia:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : nvidia_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0xa595d452u)
            {
                return agibot::convert_plan(schemas, members, 5u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::nvidia_groot:
        {
            [[maybe_unused]] unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : nvidia_groot_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0x238841f0u)
            {
                return packed_copy(input, output, 68u, required, big, rmw_buffer, finite);
            }
            return agibot::unsupported;
        }
        case platform_id::nvidia_isaac_ros:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : nvidia_isaac_ros_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0xee457942u)
            {
                return agibot::convert_plan(schemas, members, 6u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::nvidia_isaac_sim:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : nvidia_isaac_sim_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0x2b2a8dfdu)
            {
                return agibot::convert_plan(schemas, members, 7u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::pal:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : pal_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0x01a38dfbu)
            {
                return agibot::convert_plan(schemas, members, 8u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::realman:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : realman_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0x303e5d06u)
            {
                return agibot::convert_plan(schemas, members, 9u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::robotis:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : robotis_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0x5f1af85cu)
            {
                return agibot::convert_plan(schemas, members, 10u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::ros:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : ros_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0xbb8ae499u)
            {
                if(ros_mode == 3u && direction == agibot::direction::decode && input.size() == 32u && !rmw_buffer)
                    return agibot::convert_plan(schemas, members, 11u, direction, false, input, output, required, finite, false, true);
                return agibot::convert_plan(schemas, members, 11u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::ros1:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : ros1_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0x27f5eb73u)
            {
                return agibot::convert_plan(schemas, members, 12u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::ros2:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : ros2_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0xcad90ef6u)
            {
                return agibot::convert_plan(schemas, members, 13u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::trossen:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : trossen_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0x4fabe316u)
            {
                return agibot::convert_plan(schemas, members, 14u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::ubtech:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : ubtech_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0x0c404923u)
            {
                return agibot::convert_plan(schemas, members, 15u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::ufactory:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : ufactory_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0xa46bdfa4u)
            {
                return agibot::convert_plan(schemas, members, 16u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::unitree:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : unitree_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0x4eea7e32u)
            {
                return agibot::convert_plan(schemas, members, 17u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            if(type == 2u || type == 0xfcefdf1fu)
            {
                return agibot::convert_plan(schemas, members, 18u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            if(type == 3u || type == 0x2593fd18u)
            {
                return agibot::convert_plan(schemas, members, 19u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::universal_robots:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : universal_robots_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0x9d104cc1u)
            {
                return agibot::convert_plan(schemas, members, 20u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            if(type == 2u || type == 0x93ed4148u)
            {
                return agibot::convert_plan(schemas, members, 21u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            if(type == 3u || type == 0xec12bb7cu)
            {
                return agibot::convert_plan(schemas, members, 22u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        case platform_id::wasi:
        {
            [[maybe_unused]] unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : wasi_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0xa70358f3u)
            {
                return packed_copy(input, output, 24u, required, big, rmw_buffer, false);
            }
            return agibot::unsupported;
        }
        case platform_id::yaskawa:
        {
            unsigned ros_mode = 99u; bool found_prof = false;
            for(auto const& p : yaskawa_profiles) if(p.id == profile) { ros_mode = p.ros; found_prof = true; break; }
            if(!found_prof) return agibot::unsupported;
            if(type == 1u || type == 0xa334bedeu)
            {
                return agibot::convert_plan(schemas, members, 23u, direction, big, input, output, required, finite, rmw_buffer, ros_mode == 1u);
            }
            return agibot::unsupported;
        }
        default: return agibot::unsupported;
        }
    }
}
}
