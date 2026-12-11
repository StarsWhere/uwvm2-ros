#include <uwvm2/imported/ros/scene/platform_kuka_wire.h>
#include <array>
#include <cassert>
#include <string>
#include <vector>
namespace scene=uwvm2::imported::ros::scene;
namespace wire=scene::agibot;
constexpr unsigned id(std::string_view name) noexcept {
    unsigned result=2166136261u;
    for(unsigned char c:name)result=(result^c)*16777619u;
    return result;
}
int main(){
    constexpr auto fri=id("fri@1.11.0"),wrapped=id("fri@2.7.0"),type=id("kuka/fri_wire/FRICommandMessage");
    std::vector<std::uint8_t> frame{10,8,8,129,128,13,16,8,24,7}; // header ID 0x34001, counters 8 and 7
    std::array<std::uint8_t,128> dest{};std::size_t size{};
    auto run=[&](unsigned p,unsigned t,auto const& data,bool big=false){
        return scene::kuka::convert(p,t,wire::direction::encode,big,std::span{reinterpret_cast<std::uint8_t const*>(data.data()),data.size()},dest,size,true);
    };
    assert(run(fri,type,frame)==wire::ok && size==frame.size());
    assert(run(fri,type,frame,true)==wire::invalid && size==0);
    assert(run(wrapped,type,frame)==wire::invalid);
    for(auto n:{0u,1u,5u,8u}){auto short_frame=frame;short_frame.resize(n);assert(run(fri,type,short_frame)==wire::invalid);}
    frame[3]=130;assert(run(fri,type,frame)==wire::invalid);
    assert(run(id("iiqka-os2@2.0.0"),type,frame)==wire::unsupported);
    const std::string xml="<Sen Type=\"KROSHU\"><Stop>0</Stop><AK A1=\"0\" A2=\"0\" A3=\"0\" A4=\"0\" A5=\"0\" A6=\"0\"/><IPOC>4294967303</IPOC></Sen>";
    auto flag=[&](std::string const& data){return run(id("iiqka-os2@2.0.0"),id("kuka/rsi/standard/Command"),data);};
    assert(flag(xml)==wire::ok && size==xml.size());
    for(auto const& change:std::array<std::pair<std::string,std::string>,5>{{{"A1=\"0\"","A1=\"nan\""},{"A1=\"0\"","A2=\"0\""},{"<Stop>0","<Stop>2"},{"4294967303","18446744073709551616"},{"<IPOC>","<unknown/> <IPOC>"}}}){
        auto changed=xml;changed.replace(changed.find(change.first),change.first.size(),change.second);dest.fill(0xaa);
        assert(flag(changed)==wire::invalid && dest[0]==0xaa && size==0);
    }
}
