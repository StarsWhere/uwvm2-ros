#include "communication_attachment_fixture.h"
int main()
{
    fixture value;int audit[2];assert(!::socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,audit));value.selected.audit=audit[0];
    a::connection connection;assert(connection.prepare(value.configuration())==error::success);value.handshake(connection);
    assert(connection.enable_sros()==error::success);
    std::array<std::uint8_t,1200> packet{};std::size_t count{};assert(value.peer.receive(packet,count)==error::success);
    s::wire::reader enabled{std::span{packet}.subspan(16,8)};std::uint64_t kind{};assert(enabled.u64(kind)&&kind==a::enable_secure);
    connection.request_stop();assert(!connection.session_live());
    assert(value.peer.receive(packet,count)==error::success);s::wire::reader released{std::span{packet}.subspan(16,8)};
    assert(released.u64(kind)&&kind==a::release);
    assert(value.peer.receive(packet,count)!=error::success);
    connection.disconnect();::close(audit[0]);::close(audit[1]);
    std::puts("PASS secure worker stop fences control and signals peer");
}
