#pragma once
#include "platform_agibot_cdr.h"
extern "C++" {
namespace uwvm2::imported::ros::scene::fanuc
{
    struct field_run { unsigned width, count; bool floating; };
    struct packet_layout { std::uint32_t profile, type; unsigned size, first, count, low_opcode, high_opcode; bool command; };
#include "platform_fanuc_stream.inc"
    inline packet_layout const* stream_packet(std::uint32_t profile, std::uint32_t type) noexcept
    {
        auto key=std::pair{profile,type};
        auto it=std::lower_bound(std::begin(stream_packets),std::end(stream_packets),key,
            [](packet_layout const& packet,auto wanted){return std::pair{packet.profile,packet.type}<wanted;});
        return it!=std::end(stream_packets) && it->profile==profile && it->type==type ? it : nullptr;
    }
    inline agibot::status convert_stream(packet_layout const& layout, agibot::direction direction,
        std::span<std::uint8_t const> input, std::span<std::uint8_t> output, std::size_t& required) noexcept
    {
        required=0;
        if(input.size()!=layout.size)return agibot::invalid;
        bool const network=direction==agibot::direction::decode;
        auto byte=[&](unsigned i){return input[network?i:3-i];};
        std::uint32_t opcode=(std::uint32_t(byte(0))<<24)|(std::uint32_t(byte(1))<<16)|(std::uint32_t(byte(2))<<8)|byte(3);
        if(opcode!=layout.low_opcode && opcode!=layout.high_opcode)return agibot::invalid;
        if(layout.command && (input[12]>1 || input[13]>1 || input[14] || input[15]))return agibot::invalid;
        unsigned offset{};
        for(unsigned i=0;i!=layout.count;++i)
        {
            auto const& run=stream_runs[layout.first+i];
            if(layout.command && run.floating)
            {
                for(unsigned j=0;j<run.count;++j)
                {
                    auto pos=offset+j*run.width;
                    auto hi=input[pos+(network?0:run.width-1)], lo=input[pos+(network?1:run.width-2)];
                    if((hi&0x7f)==0x7f && (lo&0xf0)==0xf0)return agibot::invalid;
                }
            }
            offset+=run.width*run.count;
        }
        required=layout.size;
        if(output.size()<required)return agibot::too_large;
        offset=0;
        for(unsigned i=0;i!=layout.count;++i)
        {
            auto const& run=stream_runs[layout.first+i]; unsigned bytes=run.width*run.count;
            if(run.width==1)std::memcpy(output.data()+offset,input.data()+offset,bytes);
            else for(unsigned end=offset+bytes,pos=offset;pos<end;pos+=run.width)
                std::reverse_copy(input.begin()+pos,input.begin()+pos+run.width,output.begin()+pos);
            offset+=bytes;
        }
        return agibot::ok;
    }
}
}
