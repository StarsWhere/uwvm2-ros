#include <uwvm2/imported/ros/scene/platform_hello_robot_serial.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <span>

namespace stretch = uwvm2::imported::ros::scene::hello_robot;
namespace wire = uwvm2::imported::ros::scene::agibot;

int main()
{
    constexpr std::array<std::uint8_t, 4> payload{1, 0, 2, 255};
    constexpr std::array<std::uint8_t, 8> vendor_frame{2, 1, 5, 2, 255, 248, 64, 0};
    std::array<std::uint8_t, stretch::usb_frame_limit> buffer;
    buffer.fill(0xa5);
    auto const untouched = buffer;
    std::size_t size{};

    assert(stretch::serial_frame(wire::direction::encode, payload,
                                 std::span{buffer}.first(vendor_frame.size() - 1), size) == wire::too_large);
    assert(size == vendor_frame.size() && buffer == untouched);
    assert(stretch::serial_frame(wire::direction::encode, payload, buffer, size) == wire::ok);
    assert(size == vendor_frame.size() && std::equal(vendor_frame.begin(), vendor_frame.end(), buffer.begin()));

    buffer = untouched;
    for(auto const index : {0u, 5u, 7u})
    {
        auto broken = vendor_frame;
        broken[index] ^= 0x80;
        assert(stretch::serial_frame(wire::direction::decode, broken, buffer, size) == wire::invalid);
        assert(size == 0 && buffer == untouched);
    }
    assert(stretch::serial_frame(wire::direction::decode, vendor_frame,
                                 std::span{buffer}.first(payload.size() - 1), size) == wire::too_large);
    assert(size == payload.size() && buffer == untouched);
    assert(stretch::serial_frame(wire::direction::decode, vendor_frame, buffer, size) == wire::ok);
    assert(size == payload.size() && std::equal(payload.begin(), payload.end(), buffer.begin()));

    std::array<std::uint8_t, stretch::usb_payload_limit + 1> largest{};
    assert(stretch::serial_frame(wire::direction::encode, largest, buffer, size) == wire::too_large);
    assert(stretch::serial_frame(wire::direction::encode, std::span{largest}.first(stretch::usb_payload_limit), buffer, size) == wire::ok);
    assert(size == stretch::usb_frame_limit);
    assert(stretch::serial_frame(wire::direction::decode, buffer, largest, size) == wire::ok);
    assert(size == stretch::usb_payload_limit && std::ranges::all_of(largest, [](auto value){return value == 0;}));
}
