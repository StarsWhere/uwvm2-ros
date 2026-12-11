/** fourier driver launched through the WrosDeployer attachment protocol. */
#include "agibot_provider.h"
namespace {
constexpr std::string_view names[]{
#include "fourier_endpoint_names.inc"
};
constexpr auto& contracts=uwvm2::imported::ros::scene::agibot::fourier_endpoints;
constexpr std::string_view magic{"FRROS01",8};
static_assert(std::size(names)==std::size(contracts));
}
#include "platform_ros_driver.h"
