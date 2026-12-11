#include <uwvm2/imported/ros/scene/platform_franka_rt.h>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>

namespace f=uwvm2::imported::ros::scene::franka;
namespace wire=uwvm2::imported::ros::scene::agibot;
constexpr std::uint32_t id(std::string_view text) {
    std::uint32_t hash=2166136261u;
    for(auto c:text)hash=(hash^static_cast<unsigned char>(c))*16777619u;
    return hash;
}
int main() {
    constexpr auto version=id("libfranka@0.21.3"), pose=id("franka_fci/msg/CartesianPose");
    std::array<std::uint8_t,149> cdr{};
    cdr[1]=1;
    auto put=[&](unsigned at,double val){
        auto n=std::bit_cast<std::uint64_t>(val);
        for(unsigned i{};i<8;++i)cdr[4+8*at+i]=static_cast<std::uint8_t>(n>>(i*8));
    };
    for(unsigned i=0;i<4;++i)put(5*i,1);
    auto validate=[&](){
        std::size_t required{};
        std::array<std::uint8_t,145> decoded{};
        return f::convert(version,pose,wire::direction::decode,false,cdr,decoded,required,true);
    };
    assert(validate()==wire::ok);
    put(16,1);assert(validate()==wire::invalid);
    put(17,-1);assert(validate()==wire::ok);
    put(3,.25);assert(validate()==wire::invalid);
    put(3,0);put(5,std::numeric_limits<double>::quiet_NaN());assert(validate()==wire::invalid);
    std::size_t n{};
    assert(f::compute(version,0,{}, {},n)==wire::unsupported);
}
