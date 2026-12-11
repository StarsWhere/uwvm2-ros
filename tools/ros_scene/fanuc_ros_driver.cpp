/** fanuc driver launched through the WrosDeployer attachment protocol. */
#include "agibot_provider.h"
namespace {
constexpr std::string_view names[]{
#include "fanuc_endpoint_names.inc"
};
constexpr auto& contracts=uwvm2::imported::ros::scene::agibot::fanuc_endpoints;
constexpr std::string_view magic{"FNROS01",8};
static_assert(std::size(names)==std::size(contracts));
}
#include "platform_ros_driver.h"
