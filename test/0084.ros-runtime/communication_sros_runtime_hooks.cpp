#define main existing_worker_async_test
#include "communication_worker_async.cpp"
#undef main

struct observations {unsigned staged{},completed{};bool reject{};};
static bool stage_event(void* opaque,rpc::operation action,std::uint64_t binding,s::wire::bytes body)noexcept
{
    auto& state=*static_cast<observations*>(opaque);++state.staged;
    return !state.reject&&action==rpc::operation::topic_open&&binding==1&&body.empty();
}
static bool completed_event(void* opaque,std::uint64_t generation,std::uint64_t sequence,error result,s::communication::effect effect,s::wire::bytes body)noexcept
{
    auto& state=*static_cast<observations*>(opaque);++state.completed;
    return !state.reject&&generation==71&&sequence==1&&result==error::ok&&effect==s::communication::effect::locally_accepted&&body.empty();
}
int main()
{
    std::array<int,2> input{},output{},diagnostics{};
    assert(!::pipe2(input.data(),O_CLOEXEC|O_NONBLOCK)&&!::pipe2(output.data(),O_CLOEXEC|O_NONBLOCK)&&!::pipe2(diagnostics.data(),O_CLOEXEC|O_NONBLOCK));
    int identity=static_cast<int>(::syscall(SYS_pidfd_open,::getpid(),0));assert(identity>=0);
    std::atomic<bool> stopped{};observations recorded;a::transport transport;permission rights;
    assert(transport.prepare({input[1],output[0],diagnostics[0],identity,UINT64_MAX,&stopped},{1024,256,256,32,1000000000,1000000},71,
        {&recorded,stage_event,completed_event})==error::ok);
    a::ticket ticket;assert(transport.stage(rpc::operation::topic_open,1,{},s::communication::now()+900000000,ticket)==error::ok);
    auto held=rights.admit();assert(transport.send(ticket,held)==error::ok);held.release();
    std::array<std::uint8_t,48> frame{};s::wire::writer writer{frame};
    assert(writer.u64(rpc::reply_magic)&&writer.u64(71)&&writer.u64(1)&&writer.u64(0)&&writer.u64(1)&&writer.u64(0));
    assert(::write(output[1],frame.data(),frame.size())==static_cast<ssize_t>(frame.size()));
    assert(transport.receive(ticket)==error::ok&&transport.receive(ticket)==error::ok&&recorded.staged==1&&recorded.completed==1);
    assert(transport.acknowledge(ticket)==error::ok);recorded.reject=true;
    assert(transport.stage(rpc::operation::topic_open,1,{},s::communication::now()+900000000,ticket)==error::denied&&recorded.completed==1);
    transport.retire();for(auto fd:{input[0],input[1],output[0],output[1],diagnostics[0],diagnostics[1],identity})::close(fd);
    std::puts("PASS single validated RPC audit event and rejected stage");
}
