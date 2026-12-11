#include <uwrosv2/wire.h>
#include <uwvm2/imported/ros/scene/wire.h>
#include <array>
#include <cassert>

namespace wire = uwvm2::imported::ros::scene::wire;

int main()
{
    std::array<std::uint8_t, 32> storage{};
    constexpr std::uint64_t id{0x123456789abcdef0ULL};
    auto guest = uwrosv2_writer_init(uwrosv2_mut_bytes(storage.data(), storage.size()));
    uwrosv2_write_word(&guest, id);
    uwrosv2_write_text(&guest, uwrosv2_string("scene", 5));
    auto request = uwrosv2_written(&guest);
    assert(guest.status == 0 && request.size == 21);
    wire::reader host_input{{request.data, request.size}};
    std::uint64_t received{};
    std::string_view text;
    assert(host_input.u64(received) && received == id && host_input.text(text) && text == "scene" && host_input.done());

    wire::writer host_output{storage};
    assert(host_output.text("reply") && host_output.u64(id));
    auto response = host_output.written();
    auto reader = uwrosv2_reader_init(uwrosv2_bytes(response.data(), response.size()));
    uwrosv2_input field{};
    assert(uwrosv2_read_blob(&reader, &field) && field.size == 5);
    assert((std::string_view{reinterpret_cast<char const*>(field.data), field.size} == "reply"));
    assert(uwrosv2_read_word(&reader, &received) && received == id && uwrosv2_reader_done(&reader));

    reader = uwrosv2_reader_init(uwrosv2_bytes(response.data(), response.size() - 1));
    assert(uwrosv2_read_blob(&reader, &field) && !uwrosv2_read_word(&reader, &received) && !uwrosv2_reader_done(&reader));
}
