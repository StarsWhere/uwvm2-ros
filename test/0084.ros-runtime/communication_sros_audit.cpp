#include <uwvm2/imported/ros/scene/communication_sros_audit.h>
#include <array>
#include <cassert>
#include <cstdio>
#include <sys/socket.h>
namespace audit=uwvm2::imported::ros::scene::sros_audit;
int main()
{
    std::array<std::uint8_t,11> text{3,0,0,0,0,0,0,0,'a','b','c'};std::array<char,65> hash{};
    assert(audit::payload("std_msgs/msg/String",text,hash));
    assert(std::string_view{hash.data()}=="ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    text[0]=4;assert(!audit::payload("std_msgs/msg/String",text,hash));
    std::array<std::uint8_t,12> integer{0,1,0,0,42,0,0,0,0,0,0,0};
    assert(audit::payload("std_msgs/msg/UInt64",integer,hash));integer[1]=0;assert(!audit::payload("std_msgs/msg/UInt64",integer,hash));
    int fds[2];assert(!::socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,fds));audit::channel channel;
    assert(channel.configure(fds[0],"00112233445566778899aabbccddeeff"));
    assert(!channel.emit(1,1,"subscribe","/bad\"topic",nullptr));
    assert(channel.emit(7,9,"subscribe","/wros/test/challenge",nullptr));
    std::array<char,2048> frame{};auto n=::recv(fds[1],frame.data(),frame.size(),0);assert(n>0);
    std::string_view value{frame.data(),static_cast<std::size_t>(n)};
    assert(value.starts_with("{\"action\":\"subscribe\",\"eventSequence\":1,\"generation\":7,")&&
           value.find("\"payloadSha256\":null")!=value.npos&&value.find("\"rpcSequence\":9")!=value.npos&&
           value.find('\n')==value.npos&&value.ends_with("\"topic\":\"/wros/test/challenge\"}"));
    ::close(fds[1]);assert(!channel.emit(7,10,"subscribe","/wros/test/challenge",nullptr)&&channel.failed());
    ::close(fds[0]);std::puts("PASS bounded protected SROS audit frame");
}
