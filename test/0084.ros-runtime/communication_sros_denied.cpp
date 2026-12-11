#define UWVM_COMMUNICATION_DISPATCH_FIXTURE_ONLY
#include "communication_dispatch.cpp"
#include <sys/socket.h>

int main()
{
    auto authority=uwvm2::utils::container::make_shared<s::authority>();
    assert(authority->expose("capability.open",s::exposure::allow)==error::success);
    for(auto const& op:contract::operations)assert(authority->expose(text(op.name),s::exposure::allow)==error::success);
    auto grant=[&](char const* name,s::purpose purpose,std::initializer_list<char const*> actions)
    {
        s::grant value;value.alias=name;value.resource=name;value.kind=purpose;value.binding="native-communication";value.max_resources=1;
        for(auto action:actions)value.actions.emplace(action);assert(authority->configure(std::move(value))==error::success);
    };
    grant("context",s::purpose::context,{"context.open"});grant("node",s::purpose::node,{"node.open"});
    grant("string",s::purpose::type,{"type.describe"});grant("forbidden-challenge",s::purpose::topic,{"communication.profile.describe"});
    s::communication_dispatch dispatch{authority,111,3,limits()};
    assert(dispatch.bind("context",c::context_plan{{},profile("ctx"),0,{},c::transport::unauthenticated_loopback})==error::success);
    assert(dispatch.bind("node",c::node_plan{{},profile("node"),profile("ctx"),"robot","/scene",2})==error::success);
    c::type_plan type;type.selected=profile("string");type.type_identity="std_msgs/msg/String";type.encoding="scene-canonical";type.descriptor={1};type.validate=valid_body;
    assert(dispatch.bind("string",std::move(type))==error::success);
    assert(dispatch.bind("forbidden-challenge",c::topic_plan{{},profile("forbidden"),profile("node"),profile("string"),
        "/wasmros_qualification/challenge",c::role::subscription,quality(),64,2,128,c::overflow::reject,10000000000ULL})==error::success);
    int sockets[2];assert(!::socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,sockets));
    auto audit=uwvm2::utils::container::make_shared<s::sros_audit::channel>();
    assert(audit->configure(sockets[0],"00112233445566778899aabbccddeeff"));
    assert(dispatch.set_scenario_audit(audit.get(),audit)==error::success);
    auto native=uwvm2::utils::container::make_shared<backend>();assert(dispatch.prepare(native)==error::success);
    int instance{},other{};s::caller caller{&instance,1},foreign{&other,1};
    assert(authority->enroll(caller)==error::success&&authority->enroll(foreign)==error::success);
    s::handle context_cap{},node_cap{},type_cap{},forbidden_cap{};
    assert(authority->open(caller,"context",context_cap)==error::success&&authority->open(caller,"node",node_cap)==error::success&&
        authority->open(caller,"string",type_cap)==error::success&&authority->open(caller,"forbidden-challenge",forbidden_cap)==error::success);
    auto open=[&](contract::operation action,s::handle cap,w::bytes input)
    {
        bytes result;std::size_t needed{};auto copy=[&](w::bytes body){result.assign(body.begin(),body.end());return true;};
        assert(dispatch.invoke(caller,action,cap,input,4096,needed,copy)==error::success);
        w::reader reader{result};s::handle handle{};assert(reader.u64(handle)&&handle&&reader.done());return handle;
    };
    auto context_id=open(contract::operation::context_open,context_cap,open_profile("ctx"));
    auto node_body=encode([&](auto& out){return out.u64(context_cap)&&out.u64(context_id)&&contract::encode_profile(out,profile("node"));});
    auto node_id=open(contract::operation::node_open,node_cap,node_body);
    auto request=[&](std::string_view name,s::handle capability)
    {return encode([&](auto& out){return out.u64(node_cap)&&out.u64(node_id)&&out.u64(1)&&out.u64(capability)&&
        contract::encode_profile(out,profile("forbidden"))&&out.text(name)&&out.text("std_msgs/msg/String")&&out.text("subscription")&&
        out.u64(1)&&out.u64(c::now()+1000000000ull);});};
    auto valid=request("/wasmros_qualification/challenge",type_cap);
    assert(dispatch.preflight(caller,contract::operation::topic_open,forbidden_cap,valid.size())==error::denied);
    assert(dispatch.audit_denied_challenge(foreign,forbidden_cap,valid)==error::denied);
    auto wrong=request("/wasmros_qualification/control",type_cap);
    assert(dispatch.audit_denied_challenge(caller,forbidden_cap,wrong)==error::denied);
    assert(dispatch.audit_denied_challenge(caller,forbidden_cap,{valid.data(),valid.size()-1})==error::denied);
    assert(dispatch.audit_denied_challenge(caller,forbidden_cap,valid)==error::success);
    std::array<char,2048> frame{};auto count=::recv(sockets[1],frame.data(),frame.size(),MSG_DONTWAIT);assert(count>0);
    std::string_view item{frame.data(),static_cast<std::size_t>(count)};
    assert(item.find("\"phase\":\"denied-before-dispatch\"")!=item.npos&&item.find("\"topic\":\"/wasmros_qualification/challenge\"")!=item.npos);
    assert(::recv(sockets[1],frame.data(),frame.size(),MSG_DONTWAIT)<0&&errno==EAGAIN&&!native->publisher&&!native->subscriber);
    ::close(sockets[0]);::close(sockets[1]);std::puts("PASS denied actual topic request audit");
}
