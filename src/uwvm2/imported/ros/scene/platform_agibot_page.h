/** Bounded fragments for ROS samples larger than the authenticated driver packet. */
#pragma once
#include "platform_agibot_cdr.h"
namespace uwvm2::imported::ros::scene::agibot::pages
{
    inline constexpr unsigned header=24;
    enum kind:unsigned { put=1,commit,fetch,ack,data };
    struct part {unsigned action;std::uint64_t token;std::uint32_t offset,total;std::span<std::uint8_t const> body;};
    inline bool tagged(std::span<std::uint8_t const> b) noexcept
    {return b.size()>=4 && b[0]=='A' && b[1]=='G' && b[2]=='P' && b[3]==1;}
    inline std::uint64_t integer(std::span<std::uint8_t const> b,unsigned at,unsigned width) noexcept
    {std::uint64_t v{};for(unsigned i{};i<width;++i)v|=std::uint64_t(b[at+i])<<(i*8);return v;}
    inline bool parse(std::span<std::uint8_t const> b,bool response,part& p) noexcept
    {
        if(b.size()<header || !tagged(b) || b[5] || b[6] || b[7])return false;
        p={b[4],integer(b,8,8),static_cast<std::uint32_t>(integer(b,16,4)),static_cast<std::uint32_t>(integer(b,20,4)),b.subspan(header)};
        if(!p.token || p.total>max_frame || p.offset>p.total || p.body.size()>p.total-p.offset)return false;
        if(response)return p.action==ack?p.body.empty():p.action==data && (!p.body.empty() || p.total==0);
        if(p.action==put)return !p.body.empty();
        return p.body.empty() && (p.action==commit?p.offset==0:p.action==fetch && p.offset<p.total);
    }
    inline void write(std::span<std::uint8_t> b,kind action,std::uint64_t token,std::uint32_t offset,std::uint32_t total) noexcept
    {
        std::memset(b.data(),0,header);
        b[0]='A';b[1]='G';b[2]='P';b[3]=1;b[4]=static_cast<std::uint8_t>(action);
        for(unsigned i{};i<8;++i)b[8+i]=static_cast<std::uint8_t>(token>>(8*i));
        for(unsigned i{};i<4;++i){b[16+i]=static_cast<std::uint8_t>(offset>>(8*i));b[20+i]=static_cast<std::uint8_t>(total>>(8*i));}
    }
}
