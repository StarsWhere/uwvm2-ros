/** Pinned chassis wire and caller-role regressions. No vendor driver is linked. */
#include <uwvm2/imported/ros/scene/platform_agibot_driver.h>
#include <array>
#include <cassert>
#include <limits>

namespace scene = uwvm2::imported::ros::scene;
namespace contract = scene::agibot;
namespace platform = scene::platform_extensions;

constexpr unsigned type_id(std::string_view name)
{
    unsigned h = 2166136261u;
    for(char c : name) h = (h ^ static_cast<unsigned>(c)) * 16777619u;
    return h;
}

int main()
{
    constexpr auto scout = platform::find_agilex_profile("scout_ros@0.3.3");
    constexpr auto humble = platform::find_agilex_profile("scout_ros2@0.1.0");
    static_assert(scout->id == platform::agilex_default && scout->id != humble->id);
    static_assert(platform::find_agilex_profile("scout_ros2@9.9.9")==nullptr);
    constexpr auto header = type_id("std_msgs/msg/Header");
    // TCPROS top-level sequence can have the exact same bytes as the fragment magic.
    constexpr std::array<std::uint8_t,17> rosh{65,71,80,1, 3,0,0,0, 5,0,0,0, 1,0,0,0, 'a'};
    std::size_t n{};
    std::array<std::uint8_t,64> out{};
    auto decode=contract::direction::decode;
    assert(scene::agilex::convert(scout->id,header,decode,false,rosh,out,n)==contract::ok);
    assert(n==rosh.size() && std::equal(rosh.begin(),rosh.end(),out.begin()));
    assert(scene::agilex::convert(scout->id,header,decode,false,rosh,{},n)==contract::too_large && n==rosh.size());
    assert(scene::agilex::convert(humble->id,header,decode,false,rosh,out,n)==contract::invalid);
    std::array<std::uint8_t,49> twist{};
    unsigned moved{};
    for(auto const& route : contract::agilex_endpoints)
    {
        assert(contract::find_endpoint(route.digest)==&route);
        assert(contract::permits(&route,contract::path::agilex_feedback)==(route.role==0));
        assert(contract::permits(&route,contract::path::agilex_command)==(route.role!=0));
        assert(!contract::permits(&route,contract::path::feedback) && !contract::permits(&route,contract::path::command));
        if(route.version!=scout->id || route.request!=type_id("geometry_msgs/msg/Twist"))continue;
        ++moved;
        assert(contract::valid_packet(route,false,twist));
        twist[7]=0xf8;twist[8]=0x7f;
        assert(!contract::valid_packet(route,false,twist));
        twist[7]=0;twist[8]=0;twist[0]=1;
        assert(!contract::valid_packet(route,false,twist));twist[0]=0;
    }
    assert(moved==1);
    for(auto const& route:contract::endpoints)
        assert(!contract::permits(&route,contract::path::agilex_feedback) && !contract::permits(&route,contract::path::agilex_command));
}
