#include <uwvm2/imported/ros/scene/platform_kinova_wire.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <string_view>

namespace kinova = uwvm2::imported::ros::scene::kinova;
namespace wire = uwvm2::imported::ros::scene::agibot;

constexpr unsigned id(std::string_view name) {
    unsigned value = 2166136261u;
    for (unsigned char byte : name) value = (value ^ byte) * 16777619u;
    return value;
}

int main() {
    constexpr auto profile = id("kortex@2.8.0");
    constexpr auto feedback = id("kortex/proto/Kinova.Api.BaseCyclic.Feedback");
    constexpr std::array<std::uint8_t, 5> frame_id{0x0d, 12, 0, 0, 0};
    std::array<std::uint8_t, 16> output{};
    std::size_t size{};
    assert(kinova::convert(profile, feedback, wire::direction::decode, false, frame_id, output, size) == wire::ok);
    assert(size == frame_id.size() && std::equal(frame_id.begin(), frame_id.end(), output.begin()));

    constexpr std::array<std::uint8_t, 3> unknown{0xf8, 0x07, 1};
    assert(kinova::convert(profile, feedback, wire::direction::decode, false, unknown, output, size) == wire::ok);
    output.fill(0xca);
    assert(kinova::convert(profile, feedback, wire::direction::encode, false, unknown, output, size, true) == wire::invalid);
    assert(size == 0 && std::all_of(output.begin(), output.end(), [](auto b) { return b == 0xca; }));
    assert(kinova::convert(profile, feedback, wire::direction::decode, false, frame_id, {}, size) == wire::too_large);
    assert(size == frame_id.size());

    constexpr auto noetic = id("ros1-noetic@2.2.2");
    constexpr auto empty_response = id("kortex_driver/srv/ApplyEmergencyStop_Response");
    assert(kinova::convert(noetic, empty_response, wire::direction::decode, false, {}, output, size) == wire::ok);
    assert(size == 0);
    assert(kinova::convert(noetic, feedback, wire::direction::decode, false, frame_id, output, size) == wire::unsupported);
}
