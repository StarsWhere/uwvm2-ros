/** Bounded raw operation frame emitted only by a trusted scene process. */
#pragma once
#include <fast_io.h>
#include <fast_io_crypto.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <span>
#include <string_view>
#if defined(__linux__)
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#endif

namespace uwvm2::imported::ros::scene::sros_audit
{
#if defined(__linux__)
    inline bool payload(std::string_view type,std::span<std::uint8_t const> body,std::array<char,65>& digest)noexcept
    {
        if(type=="std_msgs/msg/String")
        {
            if(body.size()<8)return false;
            std::uint64_t size{};for(unsigned i{};i<8;++i)size|=std::uint64_t{body[i]}<<(i*8);
            if(size!=body.size()-8)return false;body=body.subspan(8);
        }
        else
        {
            auto size=type=="std_msgs/msg/UInt64"?8u:type=="geometry_msgs/msg/Point"?24u:type=="geometry_msgs/msg/Twist"?48u:0u;
            if(!size||body.size()!=size+4||body[0]!=0||body[1]!=1||body[2]!=0||body[3]!=0)return false;
            body=body.subspan(4);
        }
        fast_io::sha256_context hash;auto first=reinterpret_cast<std::byte const*>(body.data());hash.update(first,first+body.size());hash.do_final();
        std::array<std::uint8_t,32> bytes{};hash.digest_to_byte_ptr(reinterpret_cast<std::byte*>(bytes.data()));
        constexpr char digits[]="0123456789abcdef";
        for(std::size_t i{};i<bytes.size();++i){digest[2*i]=digits[bytes[i]>>4];digest[2*i+1]=digits[bytes[i]&15];}
        digest[64]='\0';return true;
    }
    class channel
    {
        int fd_{-1};std::array<char,33> session_{};std::uint64_t sequence_{};std::atomic<bool> failed_{};std::mutex mutex_;
    public:
        bool configure(int fd,std::string_view session)noexcept
        {
            if(fd_<0&&fd>=3&&session.size()==32&&session.find_first_not_of("0123456789abcdef")==session.npos)
            {fd_=fd;std::copy(session.begin(),session.end(),session_.begin());return true;}
            return false;
        }
        bool emit(std::uint64_t generation,std::uint64_t rpc,std::string_view action,std::string_view topic,char const* hash)noexcept
        {
            std::lock_guard lock{mutex_};
            if(fd_<0||failed_||!generation||generation>9007199254740991ull||!rpc||rpc>9007199254740991ull||sequence_>=9007199254740991ull||
               (action!="subscribe"&&action!="take"&&action!="publish")||topic.empty()||topic.size()>255||topic.front()!='/'||
               topic.find_first_not_of("/abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")!=topic.npos)return false;
            timespec time{};if(::clock_gettime(CLOCK_MONOTONIC,&time)||time.tv_sec<0)return false;
            std::uint64_t nanos=static_cast<std::uint64_t>(time.tv_sec)*1000000000ull+static_cast<std::uint64_t>(time.tv_nsec);
            std::array<char,2048> frame{};
            auto count=std::snprintf(frame.data(),frame.size(),
                "{\"action\":\"%.*s\",\"eventSequence\":%llu,\"generation\":%llu,\"observedNs\":\"%llu\",\"payloadSha256\":%s%.*s%s,\"phase\":\"completed\",\"result\":\"allowed\",\"rpcSequence\":%llu,\"schema\":\"wros.scene-operation.v1\",\"sessionId\":\"%s\",\"topic\":\"%.*s\"}",
                static_cast<int>(action.size()),action.data(),static_cast<unsigned long long>(sequence_+1),
                static_cast<unsigned long long>(generation),static_cast<unsigned long long>(nanos),hash?"\"":"",hash?64:4,hash?hash:"null",hash?"\"":"",
                static_cast<unsigned long long>(rpc),session_.data(),static_cast<int>(topic.size()),topic.data());
            if(count<=0||static_cast<std::size_t>(count)>=frame.size()){failed_=true;return false;}
            auto sent=::send(fd_,frame.data(),static_cast<std::size_t>(count),MSG_DONTWAIT|MSG_NOSIGNAL);
            if(sent!=count){failed_=true;return false;}++sequence_;return true;
        }
        bool failed()const noexcept{return failed_;}
        bool configured()const noexcept{return fd_>=0&&!failed_;}
        bool denied_challenge()noexcept
        {
            std::lock_guard lock{mutex_};
            if(fd_<0||failed_||sequence_>=9007199254740991ull)return false;
            timespec time{};if(::clock_gettime(CLOCK_MONOTONIC,&time)||time.tv_sec<0)return false;
            auto nanos=static_cast<std::uint64_t>(time.tv_sec)*1000000000ull+static_cast<std::uint64_t>(time.tv_nsec);
            std::array<char,1024> frame{};
            auto count=std::snprintf(frame.data(),frame.size(),
                "{\"action\":\"subscribe\",\"eventSequence\":%llu,\"generation\":null,\"observedNs\":\"%llu\",\"payloadSha256\":null,\"phase\":\"denied-before-dispatch\",\"result\":\"denied\",\"rpcSequence\":null,\"schema\":\"wros.scene-operation.v1\",\"sessionId\":\"%s\",\"topic\":\"/wasmros_qualification/challenge\"}",
                static_cast<unsigned long long>(sequence_+1),static_cast<unsigned long long>(nanos),session_.data());
            if(count<=0||static_cast<std::size_t>(count)>=frame.size()){failed_=true;return false;}
            auto sent=::send(fd_,frame.data(),static_cast<std::size_t>(count),MSG_DONTWAIT|MSG_NOSIGNAL);
            if(sent!=count){failed_=true;return false;}++sequence_;return true;
        }
    };
#else
    class channel { public: bool denied_challenge()noexcept{return false;} };
#endif
}
