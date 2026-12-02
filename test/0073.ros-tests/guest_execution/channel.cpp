// SPDX-License-Identifier: Apache-2.0
#include <uwvm2/runtime/guest_execution_observation.h>
#include <charconv>
#include <cstring>

int main(int argc,char** argv)
{
    if(argc!=3) { return 1; }
    int fd{};auto end{argv[1]+::std::strlen(argv[1])};
    auto parsed{::std::from_chars(argv[1],end,fd)};
    if(parsed.ec!=::std::errc{} || parsed.ptr!=end || !::uwvm2::runtime::guest_execution_observation::configure(fd)) { return 2; }
    ::std::array<::std::byte,32u> digest{};digest[0]=::std::byte{0xab};
    if(::std::strcmp(argv[2],"unarmed")!=0) { ::uwvm2::runtime::guest_execution_observation::arm(); }
    ::uwvm2::runtime::guest_execution_observation::observe(digest);
    ::uwvm2::runtime::guest_execution_observation::observe(digest);
    return 0;
}
