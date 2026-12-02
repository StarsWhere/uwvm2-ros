// SPDX-License-Identifier: Apache-2.0
// One optional host-only observation of a real main-module WASI call.
#pragma once
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string_view>
#if defined(__linux__)
# include <fcntl.h>
# include <sys/socket.h>
# include <sys/stat.h>
# include <unistd.h>
#endif

namespace uwvm2::runtime::guest_execution_observation
{
    // The executable exposes this schema and the exact canonical frame
    // generator to its trusted launcher. No guest input defines this event.
    inline constexpr ::std::string_view schema{R"schema({"$schema":"https://json-schema.org/draft/2020-12/schema","$id":"urn:uwvm:guest-execution:v1","type":"object","additionalProperties":false,"required":["version","kind","main_sha256"],"properties":{"version":{"const":1},"kind":{"const":"main-wasi-call"},"main_sha256":{"type":"string","pattern":"^[0-9a-f]{64}$"}}})schema"};
    inline constexpr ::std::string_view prefix{"{\"version\":1,\"kind\":\"main-wasi-call\",\"main_sha256\":\""};
    inline constexpr ::std::string_view suffix{"\"}\n"};
    using frame = ::std::array<char, prefix.size() + 64u + suffix.size()>;
    [[nodiscard]] inline bool encode(::std::string_view hash, frame& output) noexcept
    {
        if(hash.size()!=64u) { return false; }
        for(char c:hash) { if(!((c>='0'&&c<='9')||(c>='a'&&c<='f'))) { return false; } }
        ::std::size_t at{};
        for(char c:prefix) { output[at++]=c; }
        for(char c:hash) { output[at++]=c; }
        for(char c:suffix) { output[at++]=c; }
        return true;
    }
    inline ::std::atomic<int> sink{-1};
    inline ::std::atomic<bool> armed{}, attempted{};
    [[nodiscard]] inline bool configure(int fd) noexcept
    {
#if defined(__linux__)
        if(fd<3 || sink.load(::std::memory_order_relaxed)>=0) { return false; }
        struct stat st{}; struct sockaddr_storage local{},peer{}; struct ucred credential{};
        socklen_t local_size{sizeof(local)},peer_size{sizeof(peer)},cred_size{sizeof(credential)},type_size{sizeof(int)};
        int type{},flags{::fcntl(fd,F_GETFL)};
        if(flags<0 || (flags&O_ACCMODE)!=O_RDWR || ::fstat(fd,&st)!=0 || !S_ISSOCK(st.st_mode) ||
           ::getsockname(fd,reinterpret_cast<sockaddr*>(&local),&local_size)!=0 ||
           ::getpeername(fd,reinterpret_cast<sockaddr*>(&peer),&peer_size)!=0 ||
           local.ss_family!=AF_UNIX || peer.ss_family!=AF_UNIX ||
           ::getsockopt(fd,SOL_SOCKET,SO_TYPE,&type,&type_size)!=0 || type!=SOCK_STREAM ||
           ::getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&credential,&cred_size)!=0 ||
           cred_size!=sizeof(credential) || credential.pid!=::getppid() ||
           ::fcntl(fd,F_SETFD,FD_CLOEXEC)!=0 || ::fcntl(fd,F_SETFL,flags|O_NONBLOCK)!=0) { return false; }
        sink.store(fd,::std::memory_order_release);return true;
#else
        (void)fd;return false;
#endif
    }
    [[nodiscard]] inline bool enabled() noexcept { return sink.load(::std::memory_order_acquire)>=0; }
    inline void arm() noexcept { if(enabled()) { armed.store(true,::std::memory_order_release); } }
    [[nodiscard]] inline bool pending() noexcept
    { return armed.load(::std::memory_order_acquire) && !attempted.load(::std::memory_order_relaxed); }
    inline void observe(::std::array<::std::byte,32u> const& digest) noexcept
    {
#if defined(__linux__)
        if(!pending() || attempted.exchange(true,::std::memory_order_acq_rel)) { return; }
        constexpr char digits[]{"0123456789abcdef"};
        ::std::array<char,64u> hex{};
        for(::std::size_t i{};i!=digest.size();++i)
        { auto c{::std::to_integer<unsigned char>(digest[i])};hex[i*2u]=digits[c>>4u];hex[i*2u+1u]=digits[c&15u]; }
        frame bytes{};
        if(!encode({hex.data(),hex.size()},bytes)) { return; }
        int const fd{sink.exchange(-1,::std::memory_order_acq_rel)};
        if(fd>=0) { (void)::send(fd,bytes.data(),bytes.size(),MSG_DONTWAIT|MSG_NOSIGNAL);(void)::close(fd); }
#else
        (void)digest;
#endif
    }
}
