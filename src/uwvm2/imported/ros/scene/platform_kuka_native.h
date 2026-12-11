/** Checked KUKA FRI, RSI and EAC native wire views. */
#pragma once
#include "platform_agibot_cdr.h"
#include "platform_kuka_rsi.h"
extern "C++" {
namespace uwvm2::imported::ros::scene::kuka_native
{
    struct field { std::uint32_t number; std::uint16_t child; std::uint8_t kind; std::uint8_t label; std::uint16_t limit; std::uint8_t oneof; };
    struct definition { std::uint32_t start; std::uint16_t count; };
    struct entry { std::uint32_t profile, type; std::uint16_t index; };
struct wire_entry {std::uint32_t profile,type; unsigned mode,index,limit,identifier;};
#include "platform_kuka_native.inc"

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
        if(depth>=32)return false;
        auto first=members+def.start,last=first+def.count;
        std::uint64_t seen{};unsigned choices{};std::uint16_t counts[64]{};
        while(!in.empty())
        {
            std::uint64_t key{};if(!varint(in,key) || key<8 || key>0xffffffffULL)return false;
            unsigned number=static_cast<unsigned>(key>>3),wt=static_cast<unsigned>(key&7);
            auto it=std::lower_bound(first,last,number,[](field f,unsigned n){return f.number<n;});
            bool known=it!=last && it->number==number;
            if(!known && command)return false;
            unsigned kind=known?it->kind:0,expected=wire_type(kind);bool packed=known && it->label==3 && wt==2 && expected!=2;
            if(known && wt!=expected && !packed)return false;
            unsigned i=known?static_cast<unsigned>(it-first):0;
            if(known){
                auto bit=std::uint64_t{1}<<i;
                if(command && it->label!=3 && (seen&bit))return false;
                seen|=bit;
                if(command && it->oneof){auto choice=1u<<it->oneof;if(choices&choice)return false;choices|=choice;}
                if(!packed && it->label==3 && it->limit && ++counts[i]>it->limit)return false;
            }
            if(wt!=2){if(!scalar(in,wt,kind,command))return false;continue;}
            std::uint64_t n{};if(!varint(in,n) || n>in.size())return false;
            auto body=in.first(static_cast<std::size_t>(n));in=in.subspan(body.size());
            if(packed){
                while(!body.empty()){
                    if(it->limit && ++counts[i]>it->limit)return false;
                    if(!scalar(body,expected,kind,command))return false;
                }
            } else if(kind==11 && !validate(definitions[it->child],body,depth+1,command))return false;
            else if(kind==9 && (!utf8(body) || (it->limit && n>it->limit)))return false;
        }
        for(unsigned i{};i<def.count;++i)if(first[i].label==2 && !(seen&(std::uint64_t{1}<<i)))return false;
        return true;
    }
    inline constexpr auto crc_table=[]{
        std::array<std::uint32_t,256> table{};
        for(unsigned j{};j<256;++j){auto n=j;for(unsigned i{};i<8;++i)n=(n>>1)^((0u-(n&1u))&0xedb88320u);table[j]=n;}
        return table;
    }();
    inline unsigned little(bytes b) noexcept {
        return unsigned(b[0])|(unsigned(b[1])<<8)|(unsigned(b[2])<<16)|(unsigned(b[3])<<24);
    }
    // Protobuf permits fields in any order. Find the header and its identifier by tag.
    inline bool find_field(bytes in,unsigned wanted,unsigned wire,bytes& result,std::uint64_t& value) noexcept {
        while(!in.empty()){
            std::uint64_t key{};if(!varint(in,key))return false;
            auto wt=unsigned(key&7);bytes body{};
            if(wt==0){if(!varint(in,value))return false;}
            else if(wt==2){std::uint64_t n{};if(!varint(in,n)||n>in.size())return false;body=in.first(static_cast<std::size_t>(n));in=in.subspan(body.size());}
            else if(!scalar(in,wt,0,false))return false;
            if(key>>3==wanted){result=body;return wt==wire;}
        }
        return false;
    }
    inline agibot::status convert(unsigned profile,unsigned type,agibot::direction,bool big,bytes input,
                    std::span<std::uint8_t> output,std::size_t& required,bool rmw,bool command) noexcept {
        auto w=std::lower_bound(std::begin(wire_modes),std::end(wire_modes),std::pair{profile,type},
            [](wire_entry e,auto target){return std::pair{e.profile,e.type}<target;});
        if(w!=std::end(wire_modes) && w->profile==profile && w->type==type){
            if(big || rmw || input.size()>w->limit)return agibot::invalid;
            if(w->mode>=2){
                if(input.empty() || !kuka_rsi::validate((w->mode-2)/2,w->mode%2,std::string_view{reinterpret_cast<char const*>(input.data()),input.size()}))return agibot::invalid;
            }else{
                auto body=input;
                if(w->mode==1){
                    if(input.size()<8 || little(input)!=input.size()-8)return agibot::invalid;
                    body=input.subspan(4,input.size()-8);unsigned crc=0xffffffffu;
                    for(auto byte:body)crc=crc_table[(crc^byte)&255]^(crc>>8);
                    if((~crc)!=little(input.last(4)))return agibot::invalid;
                }
                bytes header{},unused{};std::uint64_t id{};
                if(!validate(definitions[w->index],body,0,command) || !find_field(body,1,2,header,id)
                    || !find_field(header,1,0,unused,id) || id!=w->identifier)return agibot::invalid;
            }
        }else if(auto def=lookup(profile,type);def){
            if(big || rmw || input.size()>agibot::max_frame || !validate(*def,input,0,command))return agibot::invalid;
        }else return agibot::unsupported;
        required=input.size();if(required>output.size())return agibot::too_large;
        if(required && input.data()!=output.data())std::memmove(output.data(),input.data(),required);
        return agibot::ok;
    }
}
}
