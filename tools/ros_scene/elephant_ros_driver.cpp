/** elephant driver launched through the WrosDeployer attachment protocol. */
#include "agibot_provider.h"
namespace {
constexpr std::string_view names[]{
#include "elephant_endpoint_names.inc"
};
constexpr auto& contracts=uwvm2::imported::ros::scene::agibot::elephant_endpoints;
constexpr std::string_view magic{"ELROS01",8};
static_assert(std::size(names)==std::size(contracts));
}
#include "platform_ros_driver.h"
