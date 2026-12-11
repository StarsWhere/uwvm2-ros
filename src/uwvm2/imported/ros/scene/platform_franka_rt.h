#pragma once
#include <cmath>
#include "platform_franka_wire.h"
extern "C++" {
namespace uwvm2::imported::ros::scene::franka {
    struct rt_op { unsigned operation{}, input_size{}, output_size{}; };
    inline rt_op operation_for(unsigned profile,unsigned type) noexcept {
        switch(type) {
#include "platform_franka_rt.inc"
            default: return {};
        }
    }
    inline agibot::status compute(unsigned profile,unsigned type,std::span<std::uint8_t const> input,
        std::span<std::uint8_t> out,std::size_t& needed) noexcept {
        needed=0;
        auto op=operation_for(profile,type);
        if(!op.operation)return agibot::unsupported;
        auto p=std::lower_bound(std::begin(profile_order),std::end(profile_order),profile,
            [](unsigned i,unsigned id){return platform_extensions::franka_profiles[i].id<id;});
        auto t=std::lower_bound(std::begin(ids),std::end(ids),type);
        if(p==std::end(profile_order) || platform_extensions::franka_profiles[*p].id!=profile ||
           t==std::end(ids) || *t!=type || !schemas[*p][t-ids].count)return agibot::unsupported;
        if(input.size()!=op.input_size)return agibot::invalid;
        auto load=[&](unsigned i) noexcept {
            std::uint64_t bits{};for(unsigned j=0;j<8;++j)bits|=std::uint64_t(input[8*i+j])<<(8*j);
            return std::bit_cast<double>(bits);
        };
        auto store=[&](unsigned i,double v) noexcept {
            if(out.size()<op.output_size)return;
            auto bits=std::bit_cast<std::uint64_t>(v);for(unsigned j{};j<8;++j)out[8*i+j]=static_cast<std::uint8_t>(bits>>(8*j));
        };
        for(unsigned i{};i<input.size()/8;++i)if(!std::isfinite(load(i)))return agibot::invalid;
        if(op.operation==1) {
            auto dt=load(0),hz=load(3);
            if(dt<0 || hz<=0)return agibot::invalid;
            auto gain=dt/(dt+1.0/(6.2831853071795864769*hz));
            auto value=gain*load(1)+(1.-gain)*load(2);
            if(!std::isfinite(value))return agibot::invalid;
            store(0,value);
        } else if(op.operation==2 || op.operation==3) {
            bool ok{};
            if(op.operation==2)ok=load(1)==1. || load(1)==-1.;
            else {
                std::array<std::uint8_t,132> cdr{};cdr[1]=1;
                std::copy(input.begin(),input.end(),cdr.begin()+4);ok=valid_geometry(1,cdr);
            }
            if(!out.empty())out[0]=static_cast<std::uint8_t>(ok);
        } else if(op.operation==4) {
            if(input.back()>1)return agibot::invalid;
            if(out.size()>=input.size()){std::copy(input.begin(),input.end(),out.begin());out[input.size()-1]=1;}
        } else {
            constexpr double dt=.001;
            for(unsigned i{};i<7;++i) {
                auto limit=load(i),previous=load(i+14);
                if(limit<0)return agibot::invalid;
                double change=(load(i+7)-previous)/dt;
                store(i,previous+std::max(std::min(change,limit),-limit)*dt);
            }
        }
        needed=op.output_size;
        return out.size()<needed ? agibot::too_large : agibot::ok;
    }
}
}
