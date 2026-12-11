/** Checked Kortex protobuf wire views. The guest uses the vendor's serialized representation. */
#pragma once
#include "platform_agibot_cdr.h"
extern "C++" {
namespace uwvm2::imported::ros::scene::kinova::cyclic
{
    struct field { std::uint32_t number; std::uint16_t child; std::uint8_t kind; bool repeated; };
    struct definition { std::uint32_t start; std::uint16_t count; };
    struct entry { std::uint32_t profile, type; std::uint16_t index; };
#include "platform_kinova_proto.inc"

    inline constexpr definition const* lookup(unsigned profile, unsigned type) noexcept
    {
        auto it=std::lower_bound(std::begin(messages),std::end(messages),entry{profile,type,0},
            [](entry a,entry b){return a.profile<b.profile || (a.profile==b.profile && a.type<b.type);});
        return it!=std::end(messages) && it->profile==profile && it->type==type ? &definitions[it->index] : nullptr;
    }

    using bytes=std::span<std::uint8_t const>;
    inline bool varint(bytes& in,std::uint64_t& n) noexcept
    {
        n=0;
        for(unsigned i=0;i<10 && !in.empty();++i)
        {
            auto b=in.front();in=in.subspan(1);
            if(i==9 && b>1)return false;
            n|=static_cast<std::uint64_t>(b&127u)<<(7*i);
            if(b<128)return true;
        }
        return false;
    }

    inline bool utf8(bytes in) noexcept
    {
        for(std::size_t i=0;i<in.size();)
        {
            unsigned lead=in[i++];if(lead<128)continue;
            unsigned n=lead<224?1:lead<240?2:3;
            if(lead<194 || lead>244 || n>in.size()-i)return false;
            auto next=in[i];
            if((lead==224 && next<160)||(lead==237 && next>=160)||(lead==240 && next<144)||(lead==244 && next>=144))return false;
            while(n--)if((in[i++]&192)!=128)return false;
        }
        return true;
    }
    inline constexpr unsigned wire_type(unsigned kind) noexcept
    {
        switch(kind) {
        case 1:case 6:case 16:return 1;
        case 9:case 11:case 12:return 2;
        case 2:case 7:case 15:return 5;
        default:return 0;
        }
    }
    inline bool scalar(bytes& in,unsigned wt,unsigned kind,bool command) noexcept
    {
        if(wt==0)
        {
            std::uint64_t n{};
            return varint(in,n) && (!command || ((kind!=8 || n<2) && ((kind!=13 && kind!=17) || n<=0xffffffffULL)));
        }
        unsigned width=wt==1?8:4;
        if((wt!=1 && wt!=5) || in.size()<width)return false;
        if(command && kind==2 && (in[3]&127)==127 && (in[2]&128))return false;
        if(command && kind==1 && (in[7]&127)==127 && (in[6]&240)==240)return false;
        in=in.subspan(width);return true;
    }
    inline bool validate(definition const& def,bytes in,unsigned depth,bool command) noexcept
    {
        if(depth>48)return false;
        auto first=members+def.start, last=first+def.count;
        while(!in.empty())
        {
            std::uint64_t key{};
            if(!varint(in,key) || key<8 || key>0xffffffffULL)return false;
            unsigned number=static_cast<unsigned>(key>>3),wt=static_cast<unsigned>(key&7);
            auto it=std::lower_bound(first,last,number,[](field a,unsigned b){return a.number<b;});
            bool known=it!=last && it->number==number;
            if(!known && command)return false;
            unsigned kind=known?it->kind:0, expected=wire_type(kind);
            bool packed=known && it->repeated && wt==2 && expected!=2;
            if(known && wt!=expected && !packed)return false;
            if(wt!=2){if(!scalar(in,wt,kind,command))return false;continue;}
            std::uint64_t n{};
            if(!varint(in,n) || n>in.size())return false;
            auto body=in.first(static_cast<std::size_t>(n));in=in.subspan(body.size());
            if(packed){while(!body.empty())if(!scalar(body,expected,kind,command))return false;}
            else if(kind==11 && !validate(definitions[it->child],body,depth+1,command))return false;
            else if(kind==9 && !utf8(body))return false;
        }
        return true;
    }
    inline agibot::status convert(definition const& def,agibot::direction,bytes input,
        std::span<std::uint8_t> output,std::size_t& required,bool finite) noexcept
    {
        required=0;
        if(input.size()>agibot::max_frame || !validate(def,input,0,finite))return agibot::invalid;
        required=input.size();if(required>output.size())return agibot::too_large;
        if(required && output.data()!=input.data())std::memmove(output.data(),input.data(),required);
        return agibot::ok;
    }
}
}
