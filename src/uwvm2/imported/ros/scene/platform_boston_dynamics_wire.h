/** @file Spot SDK Protobuf and ROS wire conversions for guest memory and reviewed driver frames. */
#pragma once
#include "platform_module.h"
#include "platform_agibot_cdr.h"
#include <bit>
#include <cmath>

namespace uwvm2::imported::ros::scene::boston_dynamics
{
    struct proto_field { std::uint32_t number; std::uint16_t nested; std::uint8_t type,repeated; };
#include "platform_boston_dynamics_tables.inc"
    using bytes=std::span<std::uint8_t const>;

    inline bool varint(bytes& input, std::uint64_t& value) noexcept
    {
        value=0;
        for(unsigned i{};i<10 && !input.empty();++i)
        {
            auto c=input.front(); input=input.subspan(1);
            if(i==9 && c>1)return false;
            value|=std::uint64_t(c&127)<<(i*7);
            if(!(c&128))return true;
        }
        return false;
    }
    inline bool take(bytes& input,std::size_t n,bytes& out) noexcept
    {
        if(n>input.size())return false;
        out=input.first(n);input=input.subspan(n);return true;
    }
    inline bool utf8(bytes data) noexcept
    {
        while(!data.empty())
        {
            auto c=data.front();data=data.subspan(1);
            if(c<128)continue;
            unsigned n=c>=0xf0?3:c>=0xe0?2:1;
            if(c<0xc2 || c>0xf4 || data.size()<n)return false;
            auto first=data.front();
            if((c==0xe0 && first<0xa0)||(c==0xed && first>=0xa0)||
               (c==0xf0 && first<0x90)||(c==0xf4 && first>=0x90))return false;
            for(auto b:data.first(n))if((b&0xc0)!=0x80)return false;
            data=data.subspan(n);
        }
        return true;
    }
    inline unsigned wire_kind(unsigned t) noexcept
    {
        switch(t)
        {
            case 1: case 6: case 16:return 1;
            case 9: case 11: case 12:return 2;
            case 10:return 3;
            case 2: case 7: case 15:return 5;
            default:return 0;
        }
    }
    inline bool primitive(bytes& input,unsigned wire,unsigned type,bool finite) noexcept
    {
        std::uint64_t value{};
        if(!wire)return varint(input,value);
        bytes chunk;
        if((wire!=1&&wire!=5) || !take(input,wire==1?8:4,chunk))return false;
        if(finite && (type==1 || type==2))
        {
            for(std::size_t i{};i<chunk.size();++i)value|=std::uint64_t(chunk[i])<<(i*8);
            return type==1 ? (value&0x7ff0000000000000ULL)!=0x7ff0000000000000ULL :
                             (value&0x7f800000u)!=0x7f800000u;
        }
        return true;
    }
    inline bool message(bytes& input,unsigned schema,unsigned depth,bool finite,unsigned end_group=0) noexcept
    {
        if(depth>=64)return false;
        std::span<proto_field const> fields{};
        if(schema<std::size(proto_schemas))
        {
            auto p=proto_schemas[schema];fields=std::span{proto_fields}.subspan(p.start,p.count);
        }
        while(!input.empty())
        {
            std::uint64_t key{};
            if(!varint(input,key) || key>UINT32_MAX || (key>>3)==0)return false;
            unsigned number=static_cast<unsigned>(key>>3),wire=static_cast<unsigned>(key&7);
            if(wire==4)return end_group && number==end_group;
            auto f=std::lower_bound(fields.begin(),fields.end(),number,[](auto const& a,unsigned n){return a.number<n;});
            bool known=f!=fields.end() && f->number==number;
            bool packed=known && f->repeated && wire==2 && wire_kind(f->type)!=2 && wire_kind(f->type)!=3;
            known=known && (wire==wire_kind(f->type) || packed);
            if(!known && finite)return false;
            if(wire==2)
            {
                std::uint64_t len{};bytes part;
                if(!varint(input,len) || len>input.size() || !take(input,static_cast<std::size_t>(len),part))return false;
                if(!known)continue;
                if(packed)
                {
                    unsigned kind=wire_kind(f->type);
                    if(kind && !finite){if(part.size()%(kind==1?8:4))return false;}
                    else while(!part.empty())if(!primitive(part,kind,f->type,finite))return false;
                }
                else if(f->type==9 && !utf8(part))return false;
                else if(f->type==11 && !message(part,f->nested,depth+1,finite))return false;
            }
            else if(wire==3)
            {
                if(!message(input,known?f->nested:65535,depth+1,finite,number))return false;
            }
            else if(!primitive(input,wire,known?f->type:0,finite))return false;
        }
        return end_group==0;
    }

    inline agibot::status convert(unsigned profile,unsigned type,agibot::direction dir,bool big,
                bytes input,std::span<std::uint8_t> output,std::size_t& required,bool finite=false,bool rmw_buffer=false) noexcept
    {
        using namespace platform_extensions;
        required=0;
        if(profile==boston_dynamics_default)
        {
            if(big || rmw_buffer)return agibot::invalid;
            if(input.size()>agibot::max_frame)return agibot::too_large;
            auto it=std::lower_bound(std::begin(proto_ids),std::end(proto_ids),type);
            if(it==std::end(proto_ids)||*it!=type)return agibot::unsupported;
            auto copy=input;
            if(!message(copy,static_cast<unsigned>(it-proto_ids),0,finite))return agibot::invalid;
            required=input.size();
            if(required>output.size())return agibot::too_large;
            if(required)std::memcpy(output.data(),input.data(),required);
            return agibot::ok;
        }
        auto it=std::lower_bound(std::begin(ros_ids),std::end(ros_ids),type);
        if(it==std::end(ros_ids)||*it!=type)return agibot::unsupported;
        for(std::size_t i{};i<std::size(boston_dynamics_profiles);++i)
        {
            auto const& p=boston_dynamics_profiles[i];
            if(p.id==profile && p.ros)return agibot::convert_plan(ros_schemas[i],ros_fields,
                static_cast<unsigned>(it-ros_ids),dir,big,input,output,required,finite,rmw_buffer,p.ros==1);
        }
        return agibot::unsupported;
    }
    inline bool valid_frame(unsigned profile,unsigned type,int stream,bool response,bytes input,bool finite) noexcept
    {
        if(stream)
        {
            if(input.empty())return false;
            auto op=input.front();input=input.subspan(1);
            if(response)
            {
                if(op!=1)return (op==0 || op==2 || op==3) && input.empty();
            }
            else if(op==1 && (stream&1))return input.empty();
            else if(op==3 || op==5 || (op==4 && (stream&1)))return input.empty();
            else if(op!=1 && !(op==2 && (stream&1)))return false;
        }
        std::size_t size{};
        auto status=boston_dynamics::convert(profile,type,agibot::direction::decode,false,input,{},size,finite);
        return status==agibot::ok || (status==agibot::too_large && size>0);
    }
}
