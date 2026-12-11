#define UWVM_COMMUNICATION_DISPATCH_FIXTURE_ONLY
#include "communication_dispatch.cpp"

int main()
{
    auto authority=uwvm2::utils::container::make_shared<s::authority>();
    assert(authority->expose("capability.open",s::exposure::allow)==error::success);
    assert(authority->expose("communication.profile.describe",s::exposure::allow)==error::success);
    s::grant allowed;allowed.alias="allowed";allowed.resource="allowed";allowed.kind=s::purpose::context;
    allowed.binding="native-communication";allowed.actions.emplace("communication.profile.describe");
    assert(authority->configure(std::move(allowed))==error::success);
    s::grant denied;denied.alias="denied";denied.resource="denied";denied.kind=s::purpose::context;
    denied.binding="native-communication";denied.actions.emplace("context.open");
    assert(authority->configure(std::move(denied))==error::success);
    auto capacity=limits();capacity.native.contexts=2;
    s::communication_dispatch dispatch{authority,111,3,capacity};
    assert(dispatch.bind("allowed",c::context_plan{{},profile("only-this-profile"),0,{},c::transport::unauthenticated_loopback})==error::success);
    assert(dispatch.bind("denied",c::context_plan{{},profile("secret-other-profile"),0,{},c::transport::unauthenticated_loopback})==error::success);
    auto native=uwvm2::utils::container::make_shared<backend>();assert(dispatch.prepare(native)==error::success);
    int identity{},foreign_identity{};s::caller who{&identity,1},foreign{&foreign_identity,1};
    assert(authority->enroll(who)==error::success&&authority->enroll(foreign)==error::success);
    s::handle cap{},other{};assert(authority->open(who,"allowed",cap)==error::success&&authority->open(who,"denied",other)==error::success);
    bytes result;std::size_t required{};auto copy=[&](w::bytes data){result.assign(data.begin(),data.end());return true;};
    auto invoke=[&](s::caller caller,s::handle selected,w::bytes input,std::size_t capacity=4096)
    {return dispatch.invoke(caller,contract::operation::profile_describe,selected,input,capacity,required,copy);};
    assert(invoke(who,cap,{},1)==error::too_large&&result.empty()&&required>1);
    assert(invoke(who,cap,{})==error::success&&!native->creations);
    w::reader decoded{result};contract::profile_view actual;
    assert(contract::read_profile(decoded,actual)&&decoded.done()&&actual.identity=="only-this-profile"&&actual.digest.size()==32);
    auto* record=schema::find("communication.profile.describe");assert(record&&schema::validate(result,record->result,{4096,256,64,32}));
    result.clear();std::uint8_t extra=0;
    assert(invoke(who,cap,{&extra,1})==error::invalid&&result.empty());
    assert(invoke(who,other,{})==error::denied&&result.empty());
    assert(invoke(foreign,cap,{})!=error::success&&result.empty());
    assert(authority->revoke("allowed",[&](auto alias){dispatch.revoke(alias);})==error::success);
    assert(invoke(who,cap,{})!=error::success&&result.empty());
    std::cout<<"PASS explicitly authorized communication profile description\n";
}
