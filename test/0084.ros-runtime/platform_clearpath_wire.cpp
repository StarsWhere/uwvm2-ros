/** Clearpath release dispatch, bounded CDR1 strings and disjoint driver roles. */
#include <uwvm2/imported/ros/scene/platform_agibot_driver.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <vector>

namespace scene = uwvm2::imported::ros::scene;
namespace platform = scene::platform_extensions;
namespace driver = scene::agibot;

constexpr unsigned type_id(std::string_view name)
{
    unsigned hash{2166136261u};
    for (char c : name) { hash = (hash ^ static_cast<unsigned char>(c)) * 16777619u; }
    return hash;
}

int main()
{
    constexpr auto jazzy = platform::find_clearpath_profile("jazzy@2.7.0");
    constexpr auto humble = platform::find_clearpath_profile("humble@1.0.1");
    static_assert(jazzy->id == platform::clearpath_default && jazzy->id != humble->id);
    static_assert(platform::find_clearpath_profile("jazzy@0.0.0") == nullptr);
    constexpr unsigned display = type_id("clearpath_platform_msgs/msg/DisplayStatus");
    for (bool big : {false, true}) {
        for (unsigned length : {49u, 50u}) {
            // Wire string length includes its terminator and the next size is aligned to four.
            std::vector<std::uint8_t> message{0, static_cast<std::uint8_t>(!big), 0, 0};
            auto size_word = [&](unsigned n) {
                while (message.size() % 4) { message.push_back(0); }
                for (unsigned i{}; i < 4; ++i) {
                    message.push_back(static_cast<std::uint8_t>(n >> ((big ? 3-i : i)*8)));
                }
            };
            size_word(length+1);
            message.insert(message.end(), length, 'x');
            message.push_back(0);
            size_word(1);
            message.push_back(0);
            std::array<std::uint8_t, 100> output;
            output.fill(0xA5);
            std::size_t used{};
            auto status = scene::clearpath::convert(jazzy->id, display, driver::direction::decode,
                                                    false, message, output, used);
            if (length > 49) {
                assert(status == driver::invalid);
                // convert() writes into VM-private scratch. The public import commits on success.
            } else {
                assert(status == driver::ok && used == 59);
                auto packed = std::span{output}.first(used);
                std::array<std::uint8_t,100> encoded{};
                assert(scene::clearpath::convert(jazzy->id, display, driver::direction::encode,
                                                 big, packed, encoded, used) == driver::ok);
                assert(used == message.size() && std::equal(message.begin(),message.end(),encoded.begin()));
            }
        }
    }
    for (auto const& route : driver::clearpath_endpoints) {
        assert(driver::permits(&route, driver::path::clearpath_feedback) == (route.role == 0));
        assert(driver::permits(&route, driver::path::clearpath_command) == (route.role != 0));
        assert(!driver::permits(&route, driver::path::boston_dynamics_feedback));
        assert(!driver::permits(&route, driver::path::boston_dynamics_command));
    }
}
