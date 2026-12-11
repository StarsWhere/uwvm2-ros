#include <uwvm2/imported/ros/scene/platform_fanuc_wire.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>

namespace scene = uwvm2::imported::ros::scene;
using scene::agibot::direction;

int main()
{
    constexpr auto profile = scene::platform_extensions::find_fanuc_profile("jazzy@2.5.0")->id;
    constexpr std::uint32_t command_packet = 0xbd9e041f; // fanuc_stream/msg/CommandPacket
    std::array<std::uint8_t, 344> packed{}, wire{}, decoded{};
    packed[0] = 201;
    packed[4] = 3;
    packed[8] = 0x34;
    packed[9] = 0x12;
    packed[13] = 1;
    packed[22] = 0xf0;
    packed[23] = 0x3f; // axis 1 is +1.0
    for (unsigned i = 0; i < 256; ++i) packed[88 + i] = static_cast<std::uint8_t>(i);
    std::size_t required{};
    assert(scene::fanuc::convert(profile, command_packet, direction::encode, false, packed, wire, required) == scene::agibot::ok);
    assert(required == wire.size() && wire[3] == 201 && wire[7] == 3 && wire[10] == 0x12 && wire[11] == 0x34);
    assert(wire[13] == 1 && wire[16] == 0x3f && wire[17] == 0xf0);
    assert(std::equal(wire.begin() + 88, wire.end(), packed.begin() + 88));
    assert(scene::fanuc::convert(profile, command_packet, direction::decode, false, wire, decoded, required) == scene::agibot::ok);
    assert(decoded == packed);

    auto reject = [&](auto bytes, direction operation) {
        auto original = decoded;
        assert(scene::fanuc::convert(profile, command_packet, operation, false, bytes, decoded, required) == scene::agibot::invalid);
        assert(required == 0 && decoded == original);
    };
    auto truncated = std::span<std::uint8_t const>(wire).first(wire.size() - 1);
    reject(truncated, direction::decode);
    auto wrong = wire;
    wrong[3] = 202; // different packet on the command route
    reject(wrong, direction::decode);
    for (unsigned offset : {12u, 13u, 14u, 15u}) {
        wrong = wire;
        wrong[offset] = 2;
        reject(wrong, direction::decode);
    }
    wrong = packed;
    wrong[86] = 0xf0;
    wrong[87] = 0x7f; // +infinity on axis 9, little endian
    reject(wrong, direction::encode);
    wrong = wire;
    wrong[80] = 0xff;
    wrong[81] = 0xf8; // NaN on axis 9, network byte order
    reject(wrong, direction::decode);
    std::array<std::uint8_t, 1> short_output{0xa5};
    assert(scene::fanuc::convert(profile, command_packet, direction::decode, false, wire, short_output, required) == scene::agibot::too_large);
    assert(short_output.front() == 0xa5 && required == packed.size());
}
