#include <uwvm2/imported/ros/scene/platform_agibot_driver.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>

namespace scene = uwvm2::imported::ros::scene;
namespace routes = scene::agibot;
namespace platform = scene::platform_extensions;

int main()
{
    constexpr auto modern = platform::find_booster_profile("ros2@0.0.0");
    constexpr auto historical = platform::find_booster_profile("robocup@0.0.0");
    static_assert(modern->id == platform::booster_default && modern->id != historical->id);
    static_assert(platform::find_booster_profile("dds@9.0.0") == nullptr);
    for(auto const& route : routes::booster_endpoints)
    {
        assert(routes::find_endpoint(route.digest) == &route);
        assert(routes::permits(&route, routes::path::booster_feedback) == (route.role == 0));
        assert(routes::permits(&route, routes::path::booster_command) == (route.role != 0));
        assert(!routes::permits(&route, routes::path::agilex_feedback));
        assert(!routes::permits(&route, routes::path::agilex_command));
        if(route.method < 0) continue;
        // Frame tag, CDR encapsulation, signed 64-bit API selector and an empty CDR string.
        for(bool little : {false,true})
        {
            std::array<std::uint8_t,18> frame{};
            frame[2] = little ? 1 : 0;
            frame[little ? 13 : 16] = 1;
            for(unsigned i{}; i<8; ++i)
                frame[5+(little ? i : 7-i)]=static_cast<std::uint8_t>(std::uint64_t(route.method)>>(8*i));
            assert(routes::valid_payload(route,false,frame));
            frame[little ? 5 : 12] ^= 1;
            assert(!routes::valid_payload(route,false,frame));
        }
    }
}
