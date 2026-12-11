#include <uwvm2/imported/ros/scene/platform_fourier_wire.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <span>
#include <vector>

namespace f = uwvm2::imported::ros::scene::fourier;
namespace a = uwvm2::imported::ros::scene::agibot;
int main()
{
    for (auto const& p : f::packets) {
        std::vector<std::uint8_t> native(p.family == 1 ? 12 + 18*8 : p.family == 2 ? 13 : 0);
        if (!p.family) {
            for (char c : p.format)
                native.resize(native.size() + (c=='b'||c=='B'?1:c=='h'||c=='H'?2:c=='d'||c=='q'||c=='Q'?8:4));
        }
        std::array<std::uint8_t,512> wire{}, back{};
        std::size_t n{};
        assert(f::convert(p.profile,p.type,a::direction::encode,false,native,wire,n)==a::ok);
        auto frame=std::span(wire).first(n);
        assert(f::convert(p.profile,p.type,a::direction::decode,false,frame,back,n)==a::ok);
        assert(n==native.size() && std::equal(native.begin(),native.end(),back.begin()));
        frame[0]^=1;
        back.fill(0x77);
        assert(f::convert(p.profile,p.type,a::direction::decode,false,frame,back,n)==a::invalid);
        assert(n==0 && std::all_of(back.begin(),back.end(),[](auto c){return c==0x77;}));
    }
}
