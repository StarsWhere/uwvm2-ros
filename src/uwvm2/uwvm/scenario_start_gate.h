/** A supervisor-owned launch barrier. This grants no guest capability. */
#pragma once
#if defined(__linux__)
#include "scenario_security.h"
#include <cerrno>
#include <climits>
#include <charconv>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace uwvm2::uwvm::scenario_start_gate
{
    inline bool await(int fd) noexcept
    {
        struct stat info{};
        int flags=::fcntl(fd,F_GETFL);
        if(fd<3 || flags<0 || (flags&O_ACCMODE)!=O_RDONLY || (flags&O_NONBLOCK) ||
           ::fstat(fd,&info) || !S_ISFIFO(info.st_mode))return false;
        char path[64]="/proc/self/fd/",target[128]{};
        auto converted=std::to_chars(path+14,path+sizeof(path)-1,fd);
        if(converted.ec!=std::errc{})return false;
        *converted.ptr='\0';
        auto length=::readlink(path,target,sizeof(target));
        if(length<8 || length>=static_cast<ssize_t>(sizeof(target)))return false;
        std::string_view name{target,static_cast<std::size_t>(length)};
        if(!name.starts_with("pipe:[") || name.back()!=']' ||
           name.substr(6,name.size()-7).find_first_not_of("0123456789")!=std::string_view::npos)return false;
        char value{},extra{};
        ssize_t count;
        do{count=::read(fd,&value,1);}while(count<0&&errno==EINTR);
        bool accepted=count==1&&value=='G';
        if(accepted)
        {
            // The supervisor closes its writer immediately after the token.
            // Reject additional bytes, even when the first one was valid.
            do{count=::read(fd,&extra,1);}while(count<0&&errno==EINTR);
            accepted=count==0;
        }
        ::close(fd);
        return accepted;
    }

    inline bool consume(int& argc,char** argv) noexcept
    {
        int index=-1,fd=-1;
        for(int i=1;i<argc;++i)
        {
            if(std::string_view{argv[i]}=="--")break;
            if(std::string_view{argv[i]}!="--scenario-start-fd")continue;
            if(index!=-1 || i+1>=argc)return false;
            index=i;auto text=std::string_view{argv[++i]};
            if(text.empty() || text.size()>7)return false;
            unsigned parsed{};
            for(char c:text)
            {
                if(c<'0'||c>'9'||parsed>(1048576u-static_cast<unsigned>(c-'0'))/10u)return false;
                parsed=parsed*10u+static_cast<unsigned>(c-'0');
            }
            if(parsed<3||parsed>1048576u)return false;
            fd=static_cast<int>(parsed);
        }
        if(index<0)return true;
        if(!await(fd) || !scenario_security::seal())return false;
        for(int i=index;i+2<=argc;++i)argv[i]=argv[i+2];
        argc-=2;
        return true;
    }
}
#endif
