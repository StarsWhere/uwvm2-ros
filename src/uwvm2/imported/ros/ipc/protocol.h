/*************************************************************
 * UlteSoft WebAssembly Virtual Machine (Version 2)          *
 * Copyright (c) 2025-present UlteSoft. All rights reserved. *
 * Licensed under the APL-2.0 License (see LICENSE file).    *
 *************************************************************/
#pragma once
#include <uwvm2/utils/container/standard.h>
#include <bit>
#include <cstddef>
#include <array>
#include <cstdint>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <limits>

namespace uwvm2::imported::ros::ipc
{
    inline constexpr std::uint32_t magic{0x32524f55}; // "UOR2" on the wire
    inline constexpr std::uint16_t abi_version{1};
    inline constexpr std::size_t header_bytes{48};
    // Wire length is u32. This is a representation bound, not a usage quota.
    inline constexpr std::uint32_t max_payload_bytes{UINT32_MAX};
    inline constexpr std::uint32_t max_timeout_ms{UINT32_MAX};
    enum class kind : std::uint16_t { hello=1, request=2, response=3, cancel=4, close=5 };
    struct frame
    {
        kind type{kind::request};
        std::uint8_t backend{};
        std::uint64_t request_id{}, response_id{}, session_id{};
        std::uint32_t error{}, timeout_ms{};
        ::uwvm2::utils::container::std_vector<std::uint8_t> payload{};
    };
    inline void put_le(std::uint8_t* dst, std::uint64_t v, unsigned n) noexcept
    {
        if constexpr(std::endian::native == std::endian::little)
        {
            if(n <= 8u) { std::memcpy(dst, &v, n); return; }
        }
        for(unsigned i{}; i != n; ++i) { dst[i] = static_cast<std::uint8_t>(v >> (8u * i)); }
    }
    inline void put(::uwvm2::utils::container::std_vector<std::uint8_t>& b, std::uint64_t v, unsigned n)
    {
        if(!n) { return; }
        auto const old{b.size()};
        b.resize(old + n);
        put_le(b.data() + old, v, n);
    }
    inline std::uint64_t get(std::uint8_t const* b, unsigned n) noexcept
    {
        if constexpr(std::endian::native == std::endian::little)
        {
            if(n == 4u) { std::uint32_t v{}; std::memcpy(&v, b, 4u); return v; }
            if(n == 8u) { std::uint64_t v{}; std::memcpy(&v, b, 8u); return v; }
            if(n == 2u) { std::uint16_t v{}; std::memcpy(&v, b, 2u); return v; }
            if(n == 1u) { return b[0]; }
            if(n == 3u) { return std::uint64_t{b[0]} | (std::uint64_t{b[1]} << 8u) | (std::uint64_t{b[2]} << 16u); }
        }
        std::uint64_t v{};
        for(unsigned i{}; i != n; ++i) { v |= std::uint64_t{b[i]} << (8u * i); }
        return v;
    }
    inline std::array<std::uint8_t,header_bytes> encode_header_fixed(frame const& f) noexcept
    {
        std::array<std::uint8_t,header_bytes> b{};
        auto* dst{b.data()};
        put_le(dst,magic,4);
        put_le(dst+4,abi_version,2);
        put_le(dst+6,static_cast<std::uint16_t>(f.type),2);
        dst[8]=f.backend;
        // bytes 9..11 remain zero-initialized
        put_le(dst+12,f.request_id,8);
        put_le(dst+20,f.response_id,8);
        put_le(dst+28,f.session_id,8);
        put_le(dst+36,static_cast<std::uint32_t>(f.payload.size()),4);
        put_le(dst+40,f.error,4);
        put_le(dst+44,f.timeout_ms,4);
        return b;
    }
    inline ::uwvm2::utils::container::std_vector<std::uint8_t> encode_header(frame const& f)
    {
        if(f.payload.size() > max_payload_bytes)
        {
#if defined(__cpp_exceptions)
            throw std::length_error("IPC frame payload exceeds u32 wire bound");
#else
            std::terminate();
#endif
        }
        auto bytes{encode_header_fixed(f)};return {bytes.begin(),bytes.end()};
    }
    inline bool decode_header(std::uint8_t const* b, std::size_t n, frame& f, std::uint32_t& length) noexcept
    {
        if(n != header_bytes || get(b,4) != magic || get(b+4,2) != abi_version || b[8] < 1 || b[8] > 2 || get(b+9,3)) { return false; }
        auto k{get(b+6,2)};
        if(k < 1 || k > 5) { return false; }
        length=static_cast<std::uint32_t>(get(b+36,4));
        if(length > max_payload_bytes) { return false; }
        f.type=static_cast<kind>(k); f.backend=b[8];
        f.request_id=get(b+12,8); f.response_id=get(b+20,8); f.session_id=get(b+28,8);
        f.error=static_cast<std::uint32_t>(get(b+40,4)); f.timeout_ms=static_cast<std::uint32_t>(get(b+44,4));
        return true;
    }
    struct request
    {
        ::uwvm2::utils::container::std_string operation{}, alias{};
        ::uwvm2::utils::container::std_vector<std::uint8_t> data{};
    };
    // Borrow metadata and data only for the synchronous encoder call; the output owns its bytes.
    struct request_view
    {
        std::string_view operation{}, alias{};
        ::uwvm2::utils::container::std_vector<std::uint8_t> const& data;
    };
    inline bool valid_token_view(std::string_view s) noexcept
    {
        if(s.empty() || s.size()>255) { return false; }
        for(auto c:s) { if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'||c=='.')) { return false; } }
        return true;
    }
    inline bool valid_token(::uwvm2::utils::container::std_string const& s) noexcept { return valid_token_view(s); }
    // Actual token lengths determine the envelope overhead. The u32 frame
    // length is a wire representation bound, not an implicit usage quota.
    inline bool request_data_fits(std::string_view operation,std::string_view alias,std::uint64_t bytes) noexcept
    {
        if(!valid_token_view(operation)||!valid_token_view(alias)) { return false; }
        return bytes<=max_payload_bytes-(8u+operation.size()+alias.size());
    }
    inline bool encode_request_view(request_view const& r, ::uwvm2::utils::container::std_vector<std::uint8_t>& b)
    {
        if(!request_data_fits(r.operation,r.alias,r.data.size())) { return false; }
        auto const overhead=8u+r.operation.size()+r.alias.size();
        if(r.data.size()>max_payload_bytes-overhead||overhead>b.max_size()||r.data.size()>b.max_size()-overhead) { return false; }
        auto const total=overhead+r.data.size();
        b.clear(); b.reserve(total); b.resize(overhead);
        auto* dst{b.data()};
        put_le(dst,r.operation.size(),2);
        put_le(dst+2,r.alias.size(),2);
        put_le(dst+4,r.data.size(),4);
        std::memcpy(dst+8,r.operation.data(),r.operation.size());
        std::memcpy(dst+8+r.operation.size(),r.alias.data(),r.alias.size());
        if(!r.data.empty()) { b.insert(b.end(),r.data.begin(),r.data.end()); }
        return true;
    }
    inline bool encode_request(request const& r, ::uwvm2::utils::container::std_vector<std::uint8_t>& b)
    {
        return encode_request_view({r.operation,r.alias,r.data},b);
    }
    inline bool decode_request(::uwvm2::utils::container::std_vector<std::uint8_t> const& b, request& r)
    {
        if(b.size()<8) { return false; }
        auto o{get(b.data(),2)},a{get(b.data()+2,2)},d{get(b.data()+4,4)};
        if(o>255||a>255||o+a+8>b.size()||d!=b.size()-8-o-a) { return false; }
        std::string_view op_view{reinterpret_cast<char const*>(b.data()+8),static_cast<std::size_t>(o)};
        std::string_view al_view{reinterpret_cast<char const*>(b.data()+8+o),static_cast<std::size_t>(a)};
        if(!valid_token_view(op_view)||!valid_token_view(al_view)) { return false; }
        r.operation.assign(op_view);
        r.alias.assign(al_view);
        r.data.assign(b.begin()+static_cast<std::ptrdiff_t>(8+o+a),b.end());
        return true;
    }
    // Host-only observations of the frame actually sent and checked. These are
    // not wire fields, Guest credentials, or evidence of native ROS acceptance.
    struct checked_call
    {
        std::uint64_t request_id{},session_id{};
        std::uint32_t peer_pid{},peer_uid{};
        bool possible_peer_effects{},response_checked{};
    };
    struct call_result { std::uint32_t error{}; ::uwvm2::utils::container::std_vector<std::uint8_t> payload{}; checked_call checked{}; };
}
