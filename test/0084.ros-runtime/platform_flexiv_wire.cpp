#include <uwvm2/imported/ros/scene/platform_flexiv_wire.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <vector>

namespace scene=uwvm2::imported::ros::scene;
using scene::agibot::direction;
constexpr unsigned id(char const* str) {
    unsigned x=2166136261u;
    while(*str) x=(x^static_cast<unsigned char>(*str++))*16777619u;
    return x;
}
int main()
{
    auto profile=scene::platform_extensions::find_flexiv_profile("jazzy@2.1.0")->id;
    constexpr auto joint=id("flexiv_rdk/msg/JointPositionCommands");
    constexpr auto cart=id("flexiv_rdk/msg/CartesianCommands");
    std::vector<std::uint8_t> source;
    auto word=[&](unsigned v){for(unsigned i{};i<4;++i)source.push_back(v>>(8*i));};
    auto real=[&](double v){auto bits=std::bit_cast<std::uint64_t>(v);for(unsigned i{};i<8;++i)source.push_back(bits>>(8*i));};
    std::array<std::uint8_t,1024> wire{},back{};std::size_t required{};
    auto reject=[&](unsigned type,std::vector<std::uint8_t> const& bad){
        auto original=wire;
        assert(scene::flexiv::convert(profile,type,direction::encode,false,bad,wire,required)==scene::agibot::invalid);
        assert(required==0 && wire==original);
    };
    auto round_trip=[&](unsigned type,bool big){
        assert(scene::flexiv::convert(profile,type,direction::encode,big,source,wire,required)==scene::agibot::ok);
        auto encoded=std::span<std::uint8_t const>(wire).first(required);
        assert(scene::flexiv::convert(profile,type,direction::decode,false,encoded,back,required)==scene::agibot::ok);
        assert(required==source.size() && std::equal(source.begin(),source.end(),back.begin()));
    };
    word(2);
    for(auto group:{3u,5u}) {word(group);for(unsigned v{};v<3;++v){word(1);real(0.5);}}
    round_trip(joint,false);round_trip(joint,true);
    {auto bad=source;bad[44]=3;reject(joint,bad);}
    {auto bad=source;bad[4]=2;reject(joint,bad);}
    {auto bad=source;bad[4]=0;reject(joint,bad);}
    {auto bad=source;bad[20]=2;reject(joint,bad);}
    {auto bad=source;bad[18]=0xf0;bad[19]=0x7f;reject(joint,bad);}
    source.clear();word(1);word(3);
    for(unsigned i{};i<25;++i)real(i==3 ? 1.0 : 0.0);
    round_trip(cart,false);round_trip(cart,true);
    {auto bad=source;bad[4]=5;reject(cart,bad);}
    {auto bad=source;bad[38]=bad[39]=0;reject(cart,bad);}
    assert(scene::flexiv::convert(profile,cart,direction::decode,false,std::span<std::uint8_t const>(wire).first(3),back,required)==scene::agibot::invalid);
}
