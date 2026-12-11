/** The Stretch USB transport sends a COBS block plus a zero delimiter in a 64-byte transfer. */
#pragma once
#include "platform_agibot_cdr.h"
#include <array>
#include <algorithm>

extern "C++" {
namespace uwvm2::imported::ros::scene::hello_robot
{
    inline constexpr std::size_t usb_frame_limit{64};
    inline constexpr std::size_t usb_payload_limit{usb_frame_limit - 4};

    inline constexpr auto crc_table=[]() constexpr {
        std::array<std::uint16_t,256> table{};
        for(unsigned index{};index!=table.size();++index)
        {
            unsigned crc=index;
            for(unsigned bit{};bit!=8;++bit)crc=(crc>>1)^((crc&1u)?0xa001u:0u);
            table[index]=static_cast<std::uint16_t>(crc);
        }
        return table;
    }();

    inline std::uint16_t serial_crc(std::span<std::uint8_t const> data) noexcept
    {
        std::uint16_t value=0xffffu;
        for(auto byte:data)value=static_cast<std::uint16_t>((value>>8)^crc_table[(value^byte)&255u]);
        return value;
    }

    inline agibot::status serial_frame(agibot::direction direction,std::span<std::uint8_t const> input,
            std::span<std::uint8_t> output,std::size_t& required) noexcept
    {
        required=0;
        if(direction==agibot::direction::encode)
        {
            if(input.size()>usb_payload_limit)return agibot::too_large;
            required=input.size()+4;
            if(output.size()<required)return agibot::too_large;
            auto const crc=serial_crc(input);
            std::size_t mark{},cursor{1};
            auto append=[&](std::uint8_t value) {
                if(value)output[cursor++]=value;
                else {output[mark]=static_cast<std::uint8_t>(cursor-mark);mark=cursor++;}
            };
            for(auto value:input)append(value);
            append(static_cast<std::uint8_t>(crc>>8));append(static_cast<std::uint8_t>(crc));
            output[mark]=static_cast<std::uint8_t>(cursor-mark);
            output[cursor]=0;
            return agibot::ok;
        }
        if(input.size()<4 || input.size()>usb_frame_limit || input.back()!=0)return agibot::invalid;
        std::array<std::uint8_t,usb_payload_limit+2> decoded{};
        std::size_t n{},pos{},end=input.size()-1;
        while(pos<end)
        {
            auto count=input[pos++];
            if(!count || static_cast<std::size_t>(count-1)>end-pos)return agibot::invalid;
            for(unsigned i=1;i<count;++i)
            {
                auto value=input[pos++];
                if(!value || n==decoded.size())return agibot::invalid;
                decoded[n++]=value;
            }
            if(pos<end) {if(n==decoded.size())return agibot::invalid;decoded[n++]=0;}
        }
        if(n<2)return agibot::invalid;
        auto const payload=std::span<std::uint8_t const>{decoded}.first(n-2);
        if(serial_crc(payload)!=static_cast<unsigned>((decoded[n-2]<<8u)|decoded[n-1]))return agibot::invalid;
        required=payload.size();
        if(output.size()<required)return agibot::too_large;
        std::copy(payload.begin(),payload.end(),output.begin());
        return agibot::ok;
    }
}
}
