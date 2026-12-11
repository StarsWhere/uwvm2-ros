/** Checked local conversion for Fourier ROS messages, Aurora LCM and FSA packets. */
#pragma once
#include "platform_module.h"
#include "platform_agibot_cdr.h"
#include <bit>
#include <cmath>
extern "C++" {
namespace uwvm2::imported::ros::scene::fourier
{
#include "platform_fourier_tables.inc"
    struct packet {unsigned profile, type, family; std::uint64_t discriminator; std::string_view format; bool command;};
    inline constexpr packet packets[]={
#include "platform_fourier_packets.inc"
    };
    inline std::uint64_t read_number(std::span<std::uint8_t const> bytes, bool big) noexcept
    {
        std::uint64_t value{};
        for(std::size_t i{};i<bytes.size();++i)
            value|=std::uint64_t(bytes[big?bytes.size()-1-i:i])<<(8u*i);
        return value;
    }
    inline agibot::status packet_convert(packet const& p, agibot::direction direction,
        std::span<std::uint8_t const> input,std::span<std::uint8_t> output,std::size_t& required,bool finite) noexcept
    {
        bool const decode=direction==agibot::direction::decode;
        std::size_t const prefix=p.family==0?1:8;
        auto body=input;
        if(decode)
        {
            if(body.size()<prefix || read_number(body.first(prefix),true)!=p.discriminator)return agibot::invalid;
            body=body.subspan(prefix);
        }
        std::size_t header{}, doubles{};
        if(p.family)
        {
            header=p.family==1?12u:13u;
            if(body.size()<header)return agibot::invalid;
            auto n=read_number(body.subspan(8,4),decode);
            auto constant=p.family==1?18u:0u;
            auto vectors=p.family==1?2u:5u;
            if(n>(agibot::max_frame-header-prefix-constant*8)/(vectors*8))return agibot::invalid;
            doubles=static_cast<std::size_t>(n)*vectors+constant;
            if(body.size()!=header+8*doubles)return agibot::invalid;
        }
        auto width=[](char c)->unsigned {switch(c){case 'b': case 'B':return 1;case 'H':case 'h':return 2;case 'f':case 'I':case 'i':return 4;case 'd':case 'q':case 'Q':return 8;default:return 0;}};
        std::size_t length{};
        for(char c:p.format)length+=width(c);
        if(!p.family && body.size()!=length)return agibot::invalid;
        auto const count=body.size()+(decode?0:prefix);
        if(count>agibot::max_frame)return agibot::too_large;
        if(finite || p.command)
        {
            auto check=[&](std::size_t off,char c) noexcept {
                if(c=='f')return std::isfinite(std::bit_cast<float>(static_cast<std::uint32_t>(read_number(body.subspan(off,4),decode))));
                if(c=='d')return std::isfinite(std::bit_cast<double>(read_number(body.subspan(off,8),decode)));
                return true;
            };
            if(p.family){for(auto i=header;i<body.size();i+=8)if(!check(i,'d'))return agibot::invalid;}
            else {std::size_t off{};for(char c:p.format){if(!check(off,c))return agibot::invalid;off+=width(c);}}
        }
        required=count;
        if(output.size()<count)return agibot::too_large;
        std::size_t pos{},dst{};
        if(!decode)for(std::size_t i{};i<prefix;++i)output[dst++]=static_cast<std::uint8_t>(p.discriminator>>(8*(prefix-1-i)));
        auto swap=[&](std::size_t n) noexcept {
            for(std::size_t i{};i<n;++i)output[dst+i]=body[pos+n-1-i];
            pos+=n;dst+=n;
        };
        if(p.family){swap(8);swap(4);if(p.family==2)swap(1);for(std::size_t i{};i<doubles;++i)swap(8);}
        else for(char c:p.format)swap(width(c));
        return agibot::ok;
    }
    inline agibot::status convert(unsigned profile,unsigned type,agibot::direction direction,bool big,
        std::span<std::uint8_t const> input,std::span<std::uint8_t> output,std::size_t& required,bool finite=false,bool rmw=false) noexcept
    {
        required=0;
        if(input.size()>agibot::max_frame)return agibot::too_large;
        std::pair<unsigned,unsigned> const key{profile,type};
        auto p=std::lower_bound(std::begin(packets),std::end(packets),key,[](packet const& a,auto b){return std::pair{a.profile,a.type}<b;});
        if(p!=std::end(packets) && p->profile==profile && p->type==type)
            return rmw?agibot::invalid:packet_convert(*p,direction,input,output,required,finite);
        auto t=std::lower_bound(std::begin(ids),std::end(ids),type);
        if(t==std::end(ids) || *t!=type)return agibot::unsupported;
        for(std::size_t i{};i<std::size(platform_extensions::fourier_profiles);++i)
            if(platform_extensions::fourier_profiles[i].id==profile)
                return agibot::convert_plan(schemas[i],members,static_cast<unsigned>(t-ids),direction,big,input,output,required,finite,rmw,platform_extensions::fourier_profiles[i].ros==1);
        return agibot::unsupported;
    }
}
}
