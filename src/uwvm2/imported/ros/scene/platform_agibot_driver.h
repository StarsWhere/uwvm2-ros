/** @file Trusted AimDK endpoint contracts for WrosDeployer-provisioned connections. */
#pragma once
#include "platform_agilex_wire.h"
#include "platform_booster_wire.h"
#include "platform_boston_dynamics_wire.h"
#include "platform_clearpath_wire.h"
#include "platform_deep_robotics_wire.h"
#include "platform_dobot_wire.h"
#include "platform_doosan_wire.h"
#include "platform_elephant_wire.h"
#include "platform_fanuc_wire.h"
#include "platform_flexiv_wire.h"
#include "platform_fourier_wire.h"
#include "platform_franka_rt.h"
#include "platform_hello_robot_wire.h"
#include "platform_kinova_wire.h"
#include "platform_kuka_wire.h"
#include "platform_remaining_wire.h"
#include "platform_agibot_page.h"
#include "schema_contract.h"
#include <array>
namespace uwvm2::imported::ros::scene::agibot
{
    struct endpoint { std::array<std::uint64_t,4> digest; unsigned version,role,request,response; bool motion; platform_extensions::platform_id platform{}; std::int32_t method{-1}; };
    enum class path {common,feedback,command,agilex_feedback,agilex_command,booster_feedback,booster_command,boston_dynamics_feedback,boston_dynamics_command,clearpath_feedback,clearpath_command,deep_robotics_feedback,deep_robotics_command,dobot_feedback,dobot_command,doosan_feedback,doosan_command,elephant_feedback,elephant_command,fanuc_feedback,fanuc_command,flexiv_feedback,flexiv_command,fourier_feedback,fourier_command,franka_feedback,franka_command,hello_robot_feedback,hello_robot_command,kinova_feedback,kinova_command,kuka_feedback,kuka_command,abb_feedback,abb_command,leju_feedback,leju_command,limx_feedback,limx_command,nvidia_feedback,nvidia_command,nvidia_groot_feedback,nvidia_groot_command,nvidia_isaac_ros_feedback,nvidia_isaac_ros_command,nvidia_isaac_sim_feedback,nvidia_isaac_sim_command,pal_feedback,pal_command,realman_feedback,realman_command,robotis_feedback,robotis_command,ros_feedback,ros_command,ros1_feedback,ros1_command,ros2_feedback,ros2_command,trossen_feedback,trossen_command,ubtech_feedback,ubtech_command,ufactory_feedback,ufactory_command,unitree_feedback,unitree_command,universal_robots_feedback,universal_robots_command,wasi_feedback,wasi_command,yaskawa_feedback,yaskawa_command};
    inline bool permits(endpoint const* e,path selected) noexcept
    {
        if(selected==path::common)return true;
        if(!e)return false;
        if(e->platform>=platform_extensions::platform_id::abb)
        {
            auto const base=static_cast<unsigned>(path::abb_feedback)+2u*(static_cast<unsigned>(e->platform)-static_cast<unsigned>(platform_extensions::platform_id::abb));
            return static_cast<unsigned>(selected)==base ? e->role==0 : static_cast<unsigned>(selected)==base+1u && e->role!=0;
        }
        if(e->platform==platform_extensions::platform_id::booster)
            return selected==path::booster_feedback ? e->role==0 : selected==path::booster_command && e->role!=0;
        if(e->platform==platform_extensions::platform_id::boston_dynamics)
            return selected==path::boston_dynamics_feedback ? e->role==0 : selected==path::boston_dynamics_command && e->role!=0;
        if(e->platform==platform_extensions::platform_id::clearpath)
            return selected==path::clearpath_feedback ? e->role==0 : selected==path::clearpath_command && e->role!=0;
        if(e->platform==platform_extensions::platform_id::deep_robotics)
            return selected==path::deep_robotics_feedback ? e->role==0 : selected==path::deep_robotics_command && e->role!=0;
        if(e->platform==platform_extensions::platform_id::dobot)
            return selected==path::dobot_feedback ? e->role==0 : selected==path::dobot_command && e->role!=0;
        if(e->platform==platform_extensions::platform_id::doosan)
            return selected==path::doosan_feedback ? e->role==0 : selected==path::doosan_command && e->role!=0;
        if(e->platform==platform_extensions::platform_id::elephant)
            return selected==path::elephant_feedback ? e->role==0 : selected==path::elephant_command && e->role!=0;
        if(e->platform==platform_extensions::platform_id::fanuc)
            return selected==path::fanuc_feedback ? e->role==0 : selected==path::fanuc_command && e->role!=0;
        if(e->platform==platform_extensions::platform_id::flexiv)
            return selected==path::flexiv_feedback ? e->role==0 : selected==path::flexiv_command && e->role!=0;
        if(e->platform==platform_extensions::platform_id::fourier)
            return selected==path::fourier_feedback ? e->role==0 : selected==path::fourier_command && e->role!=0;
        if(e->platform==platform_extensions::platform_id::franka)
            return selected==path::franka_feedback ? e->role==0 : selected==path::franka_command && e->role!=0;
        if(e->platform==platform_extensions::platform_id::hello_robot)
            return selected==path::hello_robot_feedback ? e->role==0 : selected==path::hello_robot_command && e->role!=0;
        if(e->platform==platform_extensions::platform_id::kinova)
            return selected==path::kinova_feedback ? e->role==0 : selected==path::kinova_command && e->role!=0;
        if(e->platform==platform_extensions::platform_id::kuka)
            return selected==path::kuka_feedback ? e->role==0 : selected==path::kuka_command && e->role!=0;
        if(e->platform==platform_extensions::platform_id::agilex)return selected==path::agilex_feedback ? e->role==0 : selected==path::agilex_command && e->role!=0;
        return selected==path::feedback ? e->role==0 : selected==path::command && e->motion;
    }
    inline constexpr endpoint endpoints[]{
#include "platform_agibot_routes.inc"
    };
    inline constexpr endpoint agilex_endpoints[]{
#include "platform_agilex_routes.inc"
    };
    inline constexpr schema_contract::operation agilex_carriers[]{
        {"agilex.read",{},{}}, {"agilex.publish",{},{}}, {"agilex.call",{},{}}
    };
    inline constexpr endpoint booster_endpoints[]{
#include "platform_booster_routes.inc"
    };
    inline constexpr schema_contract::operation booster_carriers[]{
        {"booster.read",{},{}}, {"booster.publish",{},{}}, {"booster.call",{},{}}
    };
    inline constexpr endpoint boston_dynamics_endpoints[]{
#include "platform_boston_dynamics_routes.inc"
    };
    inline constexpr schema_contract::operation boston_dynamics_carriers[]{
        {"boston_dynamics.read",{},{}}, {"boston_dynamics.publish",{},{}}, {"boston_dynamics.call",{},{}}
    };
    inline constexpr endpoint clearpath_endpoints[]{
#include "platform_clearpath_routes.inc"
    };
    inline constexpr schema_contract::operation clearpath_carriers[]{
        {"clearpath.read",{},{}}, {"clearpath.publish",{},{}}, {"clearpath.call",{},{}}
    };
    inline constexpr endpoint deep_robotics_endpoints[]{
#include "platform_deep_robotics_routes.inc"
    };
    inline constexpr schema_contract::operation deep_robotics_carriers[]{
        {"deep_robotics.read",{},{}}, {"deep_robotics.publish",{},{}}, {"deep_robotics.call",{},{}}
    };
    inline constexpr endpoint dobot_endpoints[]{
#include "platform_dobot_routes.inc"
    };
    inline constexpr schema_contract::operation dobot_carriers[]{
        {"dobot.read",{},{}}, {"dobot.publish",{},{}}, {"dobot.call",{},{}}
    };
    inline constexpr endpoint doosan_endpoints[]{
#include "platform_doosan_routes.inc"
    };
    inline constexpr schema_contract::operation doosan_carriers[]{
        {"doosan.read",{},{}}, {"doosan.publish",{},{}}, {"doosan.call",{},{}}
    };
    inline constexpr endpoint elephant_endpoints[]{
#include "platform_elephant_routes.inc"
    };
    inline constexpr std::uint16_t elephant_by_digest[]{
#include "platform_elephant_digest_index.inc"
    };
    static_assert(std::size(elephant_by_digest)==std::size(elephant_endpoints));
    inline constexpr schema_contract::operation elephant_carriers[]{
        {"elephant.read",{},{}}, {"elephant.publish",{},{}}, {"elephant.call",{},{}}
    };
    inline constexpr endpoint fanuc_endpoints[]{
#include "platform_fanuc_routes.inc"
    };
    inline constexpr std::uint16_t fanuc_by_digest[]{
#include "platform_fanuc_digest_index.inc"
    };
    static_assert(std::size(fanuc_by_digest)==std::size(fanuc_endpoints));
    inline constexpr schema_contract::operation fanuc_carriers[]{
        {"fanuc.read",{},{}}, {"fanuc.publish",{},{}}, {"fanuc.call",{},{}}
    };
    inline constexpr endpoint flexiv_endpoints[]{
#include "platform_flexiv_routes.inc"
    };
    inline constexpr std::uint16_t flexiv_by_digest[]{
#include "platform_flexiv_digest_index.inc"
    };
    static_assert(std::size(flexiv_by_digest)==std::size(flexiv_endpoints));
    inline constexpr schema_contract::operation flexiv_carriers[]{
        {"flexiv.read",{},{}}, {"flexiv.publish",{},{}}, {"flexiv.call",{},{}}
    };
    inline constexpr endpoint fourier_endpoints[]{
#include "platform_fourier_routes.inc"
    };
    inline constexpr std::uint16_t fourier_by_digest[]{
#include "platform_fourier_digest_index.inc"
    };
    static_assert(std::size(fourier_by_digest)==std::size(fourier_endpoints));
    inline constexpr schema_contract::operation fourier_carriers[]{
        {"fourier.read",{},{}}, {"fourier.publish",{},{}}, {"fourier.call",{},{}}
    };
    inline constexpr endpoint franka_endpoints[]{
#include "platform_franka_routes.inc"
    };
    inline constexpr std::uint16_t franka_by_digest[]{
#include "platform_franka_digest_index.inc"
    };
    static_assert(std::size(franka_by_digest)==std::size(franka_endpoints));
    inline constexpr schema_contract::operation franka_carriers[]{
        {"franka.read",{},{}}, {"franka.publish",{},{}}, {"franka.call",{},{}}
    };
    inline constexpr endpoint hello_robot_endpoints[]{
#include "platform_hello_robot_routes.inc"
    };
    inline constexpr std::uint16_t hello_robot_by_digest[]{
#include "platform_hello_robot_digest_index.inc"
    };
    static_assert(std::size(hello_robot_by_digest)==std::size(hello_robot_endpoints));
    inline constexpr schema_contract::operation hello_robot_carriers[]{
        {"hello_robot.read",{},{}}, {"hello_robot.publish",{},{}}, {"hello_robot.call",{},{}}
    };
    inline constexpr endpoint kinova_endpoints[]{
#include "platform_kinova_routes.inc"
    };
    inline constexpr std::uint16_t kinova_by_digest[]{
#include "platform_kinova_digest_index.inc"
    };
    static_assert(std::size(kinova_by_digest)==std::size(kinova_endpoints));
    inline constexpr schema_contract::operation kinova_carriers[]{
        {"kinova.read",{},{}}, {"kinova.publish",{},{}}, {"kinova.call",{},{}}
    };
    inline constexpr endpoint kuka_endpoints[]{
#include "platform_kuka_routes.inc"
    };
    inline constexpr std::uint16_t kuka_by_digest[]{
#include "platform_kuka_digest_index.inc"
    };
    static_assert(std::size(kuka_by_digest)==std::size(kuka_endpoints));
    inline constexpr schema_contract::operation kuka_carriers[]{
        {"kuka.read",{},{}}, {"kuka.publish",{},{}}, {"kuka.call",{},{}}
    };
#include "platform_remaining_routes.inc"
    inline constexpr schema_contract::operation carriers[]{
        {"agibot.read",{},{}}, {"agibot.publish",{},{}}, {"agibot.call",{},{}}
    };
    inline endpoint const* find_endpoint(std::array<std::uint64_t,4> const& digest) noexcept
    {
        auto const rem_current = std::lower_bound(std::begin(remaining_endpoints),std::end(remaining_endpoints),digest,
            [](endpoint const& e, auto const& value){return e.digest < value;});
        if(rem_current != std::end(remaining_endpoints) && rem_current->digest == digest)
            return rem_current;
        auto const hello_robot_current = std::lower_bound(std::begin(hello_robot_by_digest),std::end(hello_robot_by_digest),digest,
            [](std::uint16_t i, auto const& value){return hello_robot_endpoints[i].digest < value;});
        if(hello_robot_current != std::end(hello_robot_by_digest) && hello_robot_endpoints[*hello_robot_current].digest == digest)
            return &hello_robot_endpoints[*hello_robot_current];
        auto const kinova_current = std::lower_bound(std::begin(kinova_by_digest),std::end(kinova_by_digest),digest,
            [](std::uint16_t i, auto const& value){return kinova_endpoints[i].digest < value;});
        if(kinova_current != std::end(kinova_by_digest) && kinova_endpoints[*kinova_current].digest == digest)
            return &kinova_endpoints[*kinova_current];
        auto const kuka_current = std::lower_bound(std::begin(kuka_by_digest),std::end(kuka_by_digest),digest,
            [](std::uint16_t i, auto const& value){return kuka_endpoints[i].digest < value;});
        if(kuka_current != std::end(kuka_by_digest) && kuka_endpoints[*kuka_current].digest == digest)
            return &kuka_endpoints[*kuka_current];
        auto const franka_current = std::lower_bound(std::begin(franka_by_digest),std::end(franka_by_digest),digest,
            [](std::uint16_t i, auto const& value){return franka_endpoints[i].digest < value;});
        if(franka_current != std::end(franka_by_digest) && franka_endpoints[*franka_current].digest == digest)
            return &franka_endpoints[*franka_current];
        auto const fourier_current = std::lower_bound(std::begin(fourier_by_digest),std::end(fourier_by_digest),digest,
            [](std::uint16_t i, auto const& value){return fourier_endpoints[i].digest < value;});
        if(fourier_current != std::end(fourier_by_digest) && fourier_endpoints[*fourier_current].digest == digest)
            return &fourier_endpoints[*fourier_current];
        auto const flexiv_current = std::lower_bound(std::begin(flexiv_by_digest),std::end(flexiv_by_digest),digest,
            [](std::uint16_t i, auto const& value){return flexiv_endpoints[i].digest < value;});
        if(flexiv_current != std::end(flexiv_by_digest) && flexiv_endpoints[*flexiv_current].digest == digest)
            return &flexiv_endpoints[*flexiv_current];
        auto const fanuc_current = std::lower_bound(std::begin(fanuc_by_digest),std::end(fanuc_by_digest),digest,
            [](std::uint16_t i, auto const& value){return fanuc_endpoints[i].digest < value;});
        if(fanuc_current != std::end(fanuc_by_digest) && fanuc_endpoints[*fanuc_current].digest == digest)
            return &fanuc_endpoints[*fanuc_current];
        auto const current = std::lower_bound(std::begin(elephant_by_digest),std::end(elephant_by_digest),digest,
            [](std::uint16_t i, auto const& value){return elephant_endpoints[i].digest < value;});
        if(current != std::end(elephant_by_digest) && elephant_endpoints[*current].digest == digest)
            return &elephant_endpoints[*current];
        for(auto const& e:endpoints)if(e.digest==digest)return &e;
        for(auto const& e:agilex_endpoints)if(e.digest==digest)return &e;
        for(auto const& e:booster_endpoints)if(e.digest==digest)return &e;
        for(auto const& e:boston_dynamics_endpoints)if(e.digest==digest)return &e;
        for(auto const& e:clearpath_endpoints)if(e.digest==digest)return &e;
        for(auto const& e:deep_robotics_endpoints)if(e.digest==digest)return &e;
        for(auto const& e:dobot_endpoints)if(e.digest==digest)return &e;
        for(auto const& e:doosan_endpoints)if(e.digest==digest)return &e;
        return nullptr;
    }
    inline bool valid_payload(endpoint const& e,bool response,std::span<std::uint8_t const> bytes) noexcept
    {
        auto id=response?e.response:e.request;
        if(!id)return bytes.empty();
        std::size_t required{};
        if(e.platform!=platform_extensions::platform_id::agibot && (bytes.empty() || bytes.front()!=0))return false;
        if(e.platform==platform_extensions::platform_id::clearpath)
        {
            auto status=clearpath::convert(e.version,id,direction::decode,false,bytes.subspan(1),{},required,e.motion && !response);
            return status==ok || (status==too_large && required!=0);
        }
        if(e.platform==platform_extensions::platform_id::deep_robotics)
        {
            auto status=deep_robotics::convert(e.version,id,direction::decode,false,bytes.subspan(1),{},required,e.motion && !response);
            return status==ok || (status==too_large && required!=0);
        }
        if(e.platform==platform_extensions::platform_id::dobot)
        {
            auto status=dobot::convert(e.version,id,direction::decode,false,bytes.subspan(1),{},required,e.motion && !response);
            return status==ok || (status==too_large && required!=0);
        }
        if(e.platform==platform_extensions::platform_id::doosan)
        {
            auto status=doosan::convert(e.version,id,direction::decode,false,bytes.subspan(1),{},required,e.motion && !response);
            return status==ok || (status==too_large && required!=0);
        }
        if(e.platform==platform_extensions::platform_id::elephant)
        {
            auto status=elephant::convert(e.version,id,direction::decode,false,bytes.subspan(1),{},required,e.motion && !response);
            return status==ok || (status==too_large && required!=0);
        }
        if(e.platform==platform_extensions::platform_id::fanuc)
        {
            auto status=fanuc::convert(e.version,id,direction::decode,false,bytes.subspan(1),{},required,e.motion && !response);
            return status==ok || (status==too_large && required!=0);
        }
        if(e.platform==platform_extensions::platform_id::flexiv)
        {
            auto status=flexiv::convert(e.version,id,direction::decode,false,bytes.subspan(1),{},required,e.motion && !response);
            return status==ok || (status==too_large && required!=0);
        }
        if(e.platform==platform_extensions::platform_id::fourier)
        {
            auto status=fourier::convert(e.version,id,direction::decode,false,bytes.subspan(1),{},required,e.motion && !response);
            return status==ok || (status==too_large && required!=0);
        }
        if(e.platform==platform_extensions::platform_id::franka)
        {
            auto status=franka::convert(e.version,id,direction::decode,false,bytes.subspan(1),{},required,e.motion && !response);
            return status==ok || (status==too_large && required!=0);
        }
        if(e.platform==platform_extensions::platform_id::hello_robot)
        {
            auto status=hello_robot::convert(e.version,id,direction::decode,false,bytes.subspan(1),{},required,e.motion && !response);
            return status==ok || (status==too_large && required!=0);
        }
        if(e.platform==platform_extensions::platform_id::kinova)
        {
            auto status=kinova::convert(e.version,id,direction::decode,false,bytes.subspan(1),{},required,e.motion && !response);
            return status==ok || (status==too_large && required!=0);
        }
        if(e.platform>=platform_extensions::platform_id::abb)
        {
            auto status=remaining_platforms::convert(e.platform,e.version,id,direction::decode,false,bytes.subspan(1),{},required,e.motion && !response);
            return status==ok || (status==too_large && required!=0);
        }
        if(e.platform==platform_extensions::platform_id::kuka)
        {
            auto status=kuka::convert(e.version,id,direction::decode,false,bytes.subspan(1),{},required,e.motion && !response);
            return status==ok || (status==too_large && required!=0);
        }
        if(e.platform==platform_extensions::platform_id::boston_dynamics)
            return boston_dynamics::valid_frame(e.version,id,e.method,response,bytes.subspan(1),e.motion && !response);
        if(e.platform==platform_extensions::platform_id::booster)
        {
            auto wire=bytes.subspan(1);
            if(!response && e.method>=0)
            {
                if(wire.size()<12)return false;
                std::uint64_t method{};
                for(unsigned i{};i<8;++i)
                    method|=std::uint64_t(wire[4+i])<<(8*(wire[1]==1?i:7-i));
                if(method!=static_cast<std::uint32_t>(e.method))return false;
            }
            auto result=booster::convert(e.version,id,direction::decode,false,wire,{},required,e.motion && !response);
            return result==ok || (result==too_large && required!=0);
        }
        auto result=e.platform==platform_extensions::platform_id::agilex ? agilex::convert(e.version,id,direction::decode,false,bytes.subspan(1),{},required,e.motion && !response)
                             : convert(e.version,id,direction::decode,false,bytes,{},required,e.motion && !response);
        return result==ok || (result==too_large && required!=0);
    }
    inline bool valid_packet(endpoint const& e,bool response,std::span<std::uint8_t const> bytes) noexcept
    {
        if(!pages::tagged(bytes))return valid_payload(e,response,bytes);
        pages::part p{};
        if(e.motion || !pages::parse(bytes,response,p))return false;
        if(!response && p.action!=pages::fetch && !e.request)return !p.total && p.action==pages::commit;
        if(response && p.action==pages::data && !e.response)return !p.total;
        return true;
    }
}
