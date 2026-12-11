/** @file @brief Allocation-free canonical identities for ROSv2 child modules. */
#pragma once
#include <cstdint>
#include <string_view>
#include <array>
extern "C++" {
namespace uwvm2::imported::ros::scene::platform_extensions
{
    inline constexpr std::string_view module_prefix="uwvm_ros_v2.platform_extension.";
    inline constexpr std::string_view agibot_child="uwvm_ros_v2.platform_extension.agibot.v1";
    inline constexpr std::string_view agilex_child="uwvm_ros_v2.platform_extension.agilex.v1";
    struct agilex_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr agilex_profile agilex_profiles[]{
#include "platform_agilex_profiles.inc"
    };
    inline constexpr agilex_profile const* find_agilex_profile(std::string_view name) noexcept
    {
        for(auto const& p:agilex_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto agilex_default=find_agilex_profile("scout_ros@0.3.3")->id;
    enum class platform_id { agibot, agilex, booster, boston_dynamics, clearpath, deep_robotics, dobot, doosan, elephant, fanuc, flexiv, fourier, franka, hello_robot, kinova, kuka, abb, leju, limx, nvidia, nvidia_groot, nvidia_isaac_ros, nvidia_isaac_sim, pal, realman, robotis, ros, ros1, ros2, trossen, ubtech, ufactory, unitree, universal_robots, wasi, yaskawa };
    inline constexpr std::string_view booster_child="uwvm_ros_v2.platform_extension.booster.v1";
    struct booster_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr booster_profile booster_profiles[]{
#include "platform_booster_profiles.inc"
    };
    inline constexpr booster_profile const* find_booster_profile(std::string_view name) noexcept
    {
        for(auto const& p:booster_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto booster_default=find_booster_profile("ros2@0.0.0")->id;
    inline constexpr std::string_view boston_dynamics_child="uwvm_ros_v2.platform_extension.boston_dynamics.v1";
    struct boston_dynamics_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr boston_dynamics_profile boston_dynamics_profiles[]{
#include "platform_boston_dynamics_profiles.inc"
    };
    inline constexpr boston_dynamics_profile const* find_boston_dynamics_profile(std::string_view name) noexcept
    {
        for(auto const& p:boston_dynamics_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto boston_dynamics_default=find_boston_dynamics_profile("spot-sdk@5.0.1")->id;
    inline constexpr std::string_view clearpath_child="uwvm_ros_v2.platform_extension.clearpath.v1";
    struct clearpath_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr clearpath_profile clearpath_profiles[]{
#include "platform_clearpath_profiles.inc"
    };
    inline constexpr clearpath_profile const* find_clearpath_profile(std::string_view name) noexcept
    {
        for(auto const& p:clearpath_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto clearpath_default=find_clearpath_profile("jazzy@2.7.0")->id;
    inline constexpr std::string_view deep_robotics_child="uwvm_ros_v2.platform_extension.deep_robotics.v1";
    struct deep_robotics_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr deep_robotics_profile deep_robotics_profiles[]{
#include "platform_deep_robotics_profiles.inc"
    };
    inline constexpr deep_robotics_profile const* find_deep_robotics_profile(std::string_view name) noexcept
    {
        for(auto const& p:deep_robotics_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto deep_robotics_default=find_deep_robotics_profile("drdds@1.1.0")->id;
    inline constexpr std::string_view dobot_child="uwvm_ros_v2.platform_extension.dobot.v1";
    struct dobot_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr dobot_profile dobot_profiles[]{
#include "platform_dobot_profiles.inc"
    };
    inline constexpr dobot_profile const* find_dobot_profile(std::string_view name) noexcept
    {
        for(auto const& p:dobot_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto dobot_default=find_dobot_profile("ros2-v4@4.6.5")->id;
    inline constexpr std::string_view doosan_child="uwvm_ros_v2.platform_extension.doosan.v1";
    struct doosan_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr doosan_profile doosan_profiles[]{
#include "platform_doosan_profiles.inc"
    };
    inline constexpr doosan_profile const* find_doosan_profile(std::string_view name) noexcept
    {
        for(auto const& p:doosan_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto doosan_default=find_doosan_profile("jazzy@1.1.0")->id;
    inline constexpr std::string_view elephant_child="uwvm_ros_v2.platform_extension.elephant.v1";
    struct elephant_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr elephant_profile elephant_profiles[]{
#include "platform_elephant_profiles.inc"
    };
    inline constexpr elephant_profile const* find_elephant_profile(std::string_view name) noexcept
    {
        for(auto const& p:elephant_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto elephant_default=find_elephant_profile("humble@0.0.0")->id;
    inline constexpr std::string_view fanuc_child="uwvm_ros_v2.platform_extension.fanuc.v1";
    struct fanuc_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr fanuc_profile fanuc_profiles[]{
#include "platform_fanuc_profiles.inc"
    };
    inline constexpr fanuc_profile const* find_fanuc_profile(std::string_view name) noexcept
    {
        for(auto const& p:fanuc_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto fanuc_default=find_fanuc_profile("jazzy@2.5.0")->id;
    inline constexpr std::string_view flexiv_child="uwvm_ros_v2.platform_extension.flexiv.v1";
    struct flexiv_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr flexiv_profile flexiv_profiles[]{
#include "platform_flexiv_profiles.inc"
    };
    inline constexpr flexiv_profile const* find_flexiv_profile(std::string_view name) noexcept
    {
        for(auto const& p:flexiv_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto flexiv_default=find_flexiv_profile("jazzy@2.1.0")->id;
    inline constexpr std::string_view fourier_child="uwvm_ros_v2.platform_extension.fourier.v1";
    struct fourier_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr fourier_profile fourier_profiles[]{
#include "platform_fourier_profiles.inc"
    };
    inline constexpr fourier_profile const* find_fourier_profile(std::string_view name) noexcept
    {
        for(auto const& p:fourier_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto fourier_default=find_fourier_profile("aurora@4.1.1")->id;
    inline constexpr std::string_view franka_child="uwvm_ros_v2.platform_extension.franka.v1";
    struct franka_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr franka_profile franka_profiles[]{
#include "platform_franka_profiles.inc"
    };
    inline constexpr franka_profile const* find_franka_profile(std::string_view name) noexcept
    {
        for(auto const& p:franka_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto franka_default=find_franka_profile("ros2@3.6.1")->id;
    inline constexpr std::string_view hello_robot_child="uwvm_ros_v2.platform_extension.hello_robot.v1";
    struct hello_robot_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr hello_robot_profile hello_robot_profiles[]{
#include "platform_hello_robot_profiles.inc"
    };
    inline constexpr hello_robot_profile const* find_hello_robot_profile(std::string_view name) noexcept
    {
        for(auto const& p:hello_robot_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto hello_robot_default=find_hello_robot_profile("stretch4-jazzy@0.2.0")->id;
    inline constexpr std::string_view kinova_child="uwvm_ros_v2.platform_extension.kinova.v1";
    struct kinova_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr kinova_profile kinova_profiles[]{
#include "platform_kinova_profiles.inc"
    };
    inline constexpr kinova_profile const* find_kinova_profile(std::string_view name) noexcept
    {
        for(auto const& p:kinova_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto kinova_default=find_kinova_profile("ros2-jazzy@0.2.6")->id;
    inline constexpr std::string_view kuka_child="uwvm_ros_v2.platform_extension.kuka.v1";
    struct kuka_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr kuka_profile kuka_profiles[]{
#include "platform_kuka_profiles.inc"
    };
    inline constexpr kuka_profile const* find_kuka_profile(std::string_view name) noexcept
    {
        for(auto const& p:kuka_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto kuka_default=find_kuka_profile("iiqka-os2@2.0.0")->id;
#include "platform_remaining_profiles.inc"
    inline constexpr std::array<std::string_view,36> all_platforms{
        "abb","agibot","agilex","booster","boston_dynamics","clearpath","deep_robotics","dobot",
        "doosan","elephant","fanuc","flexiv","fourier","franka","hello_robot","kinova","kuka","leju",
        "limx","nvidia","nvidia-groot","nvidia-isaac-ros","nvidia-isaac-sim","pal","realman","robotis",
        "ros","ros1","ros2","trossen","ubtech","ufactory","unitree","universal_robots","wasi","yaskawa"};
    inline constexpr bool local_codec_module(std::string_view name) noexcept
    {
        if(!name.starts_with(module_prefix)||!name.ends_with(".v1"))return false;
        name.remove_prefix(module_prefix.size());name.remove_suffix(3);
        for(auto platform:all_platforms)if(name==platform)return true;
        return false;
    }
    inline constexpr std::uint32_t aimdk_version(std::string_view value) noexcept
    {
        if(value=="0.8.1") return 0x000801u;
        if(value=="0.8.2") return 0x000802u;
        if(value=="0.9.0") return 0x000900u;
        if(value=="1.0.0") return 0x010000u;
        if(value=="1.1.0") return 0x010100u;
        return 0;
    }
    /** @brief Source-reviewed platform identifiers for permission-only foundation profiles.
     * @details These names follow the pinned SDK platform source inventory.
     * They contain no executable, protocol parser, vendor callback or discovery
     * mechanism. Revision v1 identifies this foundation policy, not a vendor
     * driver version. A platform name never proves vendor compatibility.
     */
    inline constexpr std::array<std::string_view,32> foundation_platforms{
        "abb","agibot","agilex","booster","boston_dynamics","clearpath","deep_robotics","dobot",
        "doosan","elephant","fanuc","flexiv","fourier","franka","hello_robot","kinova","kuka","leju",
        "limx","nvidia","nvidia-groot","nvidia-isaac-ros","nvidia-isaac-sim","pal","realman","robotis",
        "trossen","ubtech","ufactory","unitree","universal_robots","yaskawa"};
    inline bool foundation_module(std::string_view name)noexcept
    {
        if(!name.starts_with(module_prefix)||!name.ends_with(".v1"))return false;
        name.remove_prefix(module_prefix.size());name.remove_suffix(3);
        for(auto platform:foundation_platforms)if(name==platform)return true;
        return false;
    }
    /** @brief Parse one exact child ABI name without allocating or accepting aliases.
     * @details The platform is a lowercase SDK identifier, including '_' and
     * '-' where present. A positive decimal protocol major is allowed only at
     * the final module boundary. Wildcards, nested platform names, leading-zero
     * versions and trailing components are refused. No platform is enabled by
     * successfully parsing its name.
     */
    inline bool module_name(std::string_view name)noexcept
    {
        if(name.size()>255||!name.starts_with(module_prefix))return false;
        name.remove_prefix(module_prefix.size());auto at=name.find('.');
        if(at==name.npos||!at||name.front()<'a'||name.front()>'z')return false;
        for(char c:name.substr(0,at))if((c<'a'||c>'z')&&(c<'0'||c>'9')&&c!='_'&&c!='-')return false;
        name.remove_prefix(at+1);
        if(name.size()<2||name.front()!='v'||name[1]<'1'||name[1]>'9')return false;
        name.remove_prefix(1);std::uint32_t major{};
        for(char c:name)
        {if(c<'0'||c>'9'||major>(UINT32_MAX-static_cast<unsigned>(c-'0'))/10)return false;major=major*10+static_cast<unsigned>(c-'0');}
        return major!=0;
    }
}
}
