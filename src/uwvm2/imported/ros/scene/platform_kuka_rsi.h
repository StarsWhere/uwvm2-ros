/** Validate the three XML layouts shipped in the KUKA RSI Ethernet configuration. */
#pragma once
#include <charconv>
#include <cmath>
#include <string_view>
extern "C++" {
namespace uwvm2::imported::ros::scene::kuka_rsi {
using view=std::string_view;
struct reader {
    view rest;
    static constexpr bool whitespace(char c) noexcept { return c==' ' || c=='\t' || c=='\r' || c=='\n'; }
    void spaces() noexcept { while(!rest.empty() && whitespace(rest.front()))rest.remove_prefix(1); }
    bool take(view s) noexcept { if(!rest.starts_with(s))return false;rest.remove_prefix(s.size());return true; }
    view word() noexcept {
        std::size_t i{};for(;i<rest.size();++i){char c=rest[i];if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'))break;}
        auto result=rest.substr(0,i);rest.remove_prefix(i);return result;
    }
    bool quoted(view& result) noexcept {
        if(rest.empty() || (rest[0]!='"' && rest[0]!='\''))return false;
        char q=rest[0];rest.remove_prefix(1);auto end=rest.find(q);
        if(end==view::npos)return false;result=rest.substr(0,end);rest.remove_prefix(end+1);return true;
    }
};
inline bool unsigned_value(view s) noexcept {
    if(s.empty())return false;
    std::uint64_t value{};auto [ptr,err]=std::from_chars(s.data(),s.data()+s.size(),value);
    return err==std::errc{} && ptr==s.data()+s.size();
}
inline bool real(view s) noexcept {
    if(s.empty())return false;
    if(s.front()=='+')s.remove_prefix(1);
    if(s.empty())return false;
    double d{};auto [p,e]=std::from_chars(s.data(),s.data()+s.size(),d,std::chars_format::general);
    return e==std::errc{} && p==s.data()+s.size() && std::isfinite(d);
}
inline bool validate(unsigned layout,bool command,view input) noexcept {
    reader x{input};x.spaces();
    if(!x.take(command?"<Sen":"<Rob") || x.rest.empty() || !reader::whitespace(x.rest.front()))return false;
    x.spaces();auto attr=x.word();if(attr!="TYPE" && attr!="Type")return false;
    x.spaces();if(!x.take("="))return false;x.spaces();view origin{};
    if(!x.quoted(origin) || origin!=(command?"KROSHU":"KUKA"))return false;
    x.spaces();if(!x.take(">"))return false;
    constexpr view tags[]={"RIst","AIPos","EIPos","Delay","GPIO","IPOC","Stop","AK","EK"};
    unsigned seen{};unsigned required=command?((1u<<5)|(1u<<6)|(1u<<7)):((1u<<0)|(1u<<1)|(1u<<3)|(1u<<5));
    if(layout==1)required|=1u<<4;
    if(layout==2)required|=1u<<(command?8:2);
    for(;;){
        x.spaces();if(x.take(command?"</Sen>":"</Rob>"))break;
        if(!x.take("<"))return false;auto tag=x.word();unsigned id{};
        for(;id<std::size(tags) && tags[id]!=tag;++id){}
        if(id==std::size(tags) || (seen&(1u<<id)) || (!(required&(1u<<id)) && (command || id!=2)))return false;
        seen|=1u<<id;
        if(id==5 || id==6){
            x.spaces();if(!x.take(">"))return false;auto end=x.rest.find('<');if(end==view::npos)return false;
            auto value=x.rest.substr(0,end);x.rest.remove_prefix(end);
            if(id==5?!unsigned_value(value):(value!="0" && value!="1"))return false;
            if(!x.take(id==5?"</IPOC>":"</Stop>"))return false;
            continue;
        }
        unsigned attrs{},count=(id==3 || id==8)?1u:id==4?(command?1u:2u):6u;
        for(;;){
            if(x.take("/>"))break;
            if(x.rest.empty() || !reader::whitespace(x.rest.front()))return false;
            x.spaces();if(x.take("/>"))break;auto key=x.word();x.spaces();if(!x.take("="))return false;
            x.spaces();view val{};if(!x.quoted(val))return false;
            unsigned pos=count;
            if(id==0 && key.size()==1){auto i=view("XYZABC").find(key[0]);if(i!=view::npos)pos=static_cast<unsigned>(i);}
            else if(id==3 && key=="D")pos=0;
            else if(key.size()==2 && key[0]==(id==2 || id==8?'E':id==4?'0':'A') && key[1]>='1' && key[1]<='6')pos=static_cast<unsigned>(key[1]-'1');
            if(pos>=count || (attrs&(1u<<pos)))return false;
            if(id==3?!unsigned_value(val):id==4?(val!="0" && val!="1" && val!="TRUE" && val!="FALSE"):!real(val))return false;
            attrs|=1u<<pos;
        }
        if(attrs!=(1u<<count)-1)return false;
    }
    x.spaces();return x.rest.empty() && (seen&required)==required;
}
}
}
