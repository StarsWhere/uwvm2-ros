/** Supervisor-provisioned single SROS worker. No guest path or socket is opened. */
#include <uwvm2/imported/ros/scene/communication_attachment.h>
#include <uwvm2/imported/ros/scene/native/communication_sros_network.h>
#include <uwvm2/uwvm/scenario_security.h>
#include <fast_io.h>
#include <atomic>
#include <charconv>
#include <csignal>
#include <cstddef>
#include <thread>

namespace s=uwvm2::imported::ros::scene;
namespace a=s::communication_attachment;
namespace w=s::communication_worker;
namespace c=s::communication;
namespace wire=s::wire;
extern "C" bool uwvm_sros_configure(std::uint64_t,std::uint64_t,int)noexcept;
extern "C" bool uwvm_sros_enable(void*)noexcept;
extern "C" bool uwvm_sros_set_audit(int,char const*)noexcept;
extern "C" bool uwvm_communication_prepare(wire::bytes,w::startup_limits const&,w::prepared_backend&)noexcept;
extern "C" int uwvm_communication_serve(void*)noexcept;

namespace
{
    bool number(char const* text,std::uint64_t& out)noexcept
    {std::string_view value{text};auto parsed=std::from_chars(value.data(),value.data()+value.size(),out);return !value.empty()&&parsed.ec==std::errc{}&&parsed.ptr==value.data()+value.size();}
    bool hex(char const* text,std::span<std::uint8_t> out)noexcept
    {
        std::string_view value{text};if(value.size()!=out.size()*2)return false;
        auto nibble=[](char x){return x>='0'&&x<='9'?x-'0':x>='a'&&x<='f'?x-'a'+10:-1;};
        for(std::size_t i{};i<out.size();++i){int a=nibble(value[2*i]),b=nibble(value[2*i+1]);if(a<0||b<0)return false;out[i]=static_cast<std::uint8_t>(a*16+b);}
        return true;
    }
    bool read_exact(int fd,std::span<std::uint8_t> value)noexcept
    {
        std::size_t at{};while(at<value.size())
        {auto n=::read(fd,value.data()+at,value.size()-at);if(n<0&&errno==EINTR)continue;if(n<=0)return false;at+=static_cast<std::size_t>(n);}return true;
    }
    bool audit_endpoint(int fd)noexcept
    {
        int type{};socklen_t size=sizeof(type);sockaddr_storage address{};
        if(::getsockopt(fd,SOL_SOCKET,SO_TYPE,&type,&size)||type!=SOCK_SEQPACKET)return false;
        size=sizeof(address);if(::getpeername(fd,reinterpret_cast<sockaddr*>(&address),&size)||address.ss_family!=AF_UNIX)return false;
        ucred peer{};size=sizeof(peer);return !::getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&peer,&size)&&size==sizeof(peer)&&peer.uid==0;
    }
    bool profile(int fd,std::uint64_t length,std::array<std::uint8_t,32> const& expected,
                 uwvm2::utils::container::std_vector<std::uint8_t>& output)
    {
        struct stat info{};int seals=::fcntl(fd,F_GET_SEALS);
        constexpr int required=F_SEAL_SEAL|F_SEAL_SHRINK|F_SEAL_GROW|F_SEAL_WRITE;
        if(::fstat(fd,&info)||!S_ISREG(info.st_mode)||info.st_size<0||static_cast<std::uint64_t>(info.st_size)!=length||
           !length||length>16u*1024u*1024u||seals<0||(seals&required)!=required)return false;
        output.resize(static_cast<std::size_t>(length));std::size_t at{};
        while(at<output.size())
        {auto n=::pread(fd,output.data()+at,output.size()-at,static_cast<off_t>(at));if(n<0&&errno==EINTR)continue;if(n<=0)return false;at+=static_cast<std::size_t>(n);}
        fast_io::sha256_context sha;sha.update(reinterpret_cast<std::byte const*>(output.data()),reinterpret_cast<std::byte const*>(output.data()+output.size()));sha.do_final();
        std::array<std::uint8_t,32> actual{};sha.digest_to_byte_ptr(reinterpret_cast<std::byte*>(actual.data()));return actual==expected;
    }
}

int main(int argc,char** argv)
{
    if(argc!=27)return 100;
    if(!uwvm2::uwvm::scenario_security::seal())return 99;
    std::array<int,15> descriptors{};
    // control, readiness, PID pipe, seven peer pipes, profile, time namespace, audit.
    for(std::size_t i{};i<10;++i)
    {std::uint64_t n{};if(!number(argv[1+i],n)||n<3||n>INT32_MAX)return 101;descriptors[i]=static_cast<int>(n);}
    for(auto [slot,arg]:{std::pair{10,11},std::pair{11,18},std::pair{12,19},std::pair{13,26}})
    {std::uint64_t n{};if(!number(argv[arg],n)||n<3||n>INT32_MAX)return 101;descriptors[slot]=static_cast<int>(n);}
    for(std::size_t i{};i<14;++i)for(std::size_t j{};j<i;++j)if(descriptors[i]==descriptors[j])return 102;
    auto control=descriptors[0],ready=descriptors[1],pid_pipe=descriptors[2],profile_fd=descriptors[10],time_fd=descriptors[11],audit=descriptors[12];
    std::uint64_t bytes{},stderr_bytes{},net_device{},net_inode{};
    if(!number(argv[12],bytes)||!number(argv[15],stderr_bytes)||stderr_bytes>65536||
       !number(argv[16],net_device)||!number(argv[17],net_inode))return 103;
    std::array<std::uint8_t,32> profile_digest{};if(!hex(argv[13],profile_digest))return 104;
    std::string_view identity{argv[14]};if(identity.empty()||identity.size()>s::buffers::maximum_identity||identity.find('\0')!=identity.npos)return 104;
    std::array<std::uint8_t,112> scope{};
    for(std::size_t i{};i<5;++i)if(!hex(argv[20+i],std::span{scope}.subspan(i*16,16)))return 104;
    if(!hex(argv[25],std::span{scope}.subspan(80,32)))return 104;
    for(std::size_t i{};i<5;++i)if(std::none_of(scope.begin()+i*16,scope.begin()+(i+1)*16,[](auto x){return x!=0;}))return 104;
    if(std::none_of(scope.begin()+80,scope.end(),[](auto x){return x!=0;}))return 104;
    int initial_namespace=descriptors[13];
    if(!audit_endpoint(audit)||!uwvm_sros_set_audit(audit,argv[24])||!c::ros2::sros_network::preflight(net_device,net_inode,initial_namespace))return 105;
    std::array<struct stat,7> pipe_info{};
    for(std::size_t i{};i<7;++i)
    {
        bool reading=i==0||i==3||i==5;
        if(!s::communication_pipe::anonymous(descriptors[3+i],reading,pipe_info[i]))return 106;
        for(std::size_t j{};j<i;++j)if(pipe_info[i].st_dev==pipe_info[j].st_dev&&pipe_info[i].st_ino==pipe_info[j].st_ino)return 106;
    }
    uwvm2::utils::container::std_vector<std::uint8_t> manifest;
    if(!profile(profile_fd,bytes,profile_digest,manifest))return 107;
    ::close(profile_fd);
    s::communication_worker_configuration::specification spec;
    if(s::communication_worker_configuration::decode(manifest,16u*1024u*1024u,spec)!=s::error::success||!uwvm_sros_configure(net_device,net_inode,initial_namespace))return 108;
    std::array<std::uint8_t,8> pid_bytes{};if(!read_exact(pid_pipe,pid_bytes))return 109;::close(pid_pipe);
    wire::reader pid_reader{pid_bytes};std::uint64_t runtime_pid{};if(!pid_reader.u64(runtime_pid)||!runtime_pid||runtime_pid>INT32_MAX)return 109;
    s::drivers::channel channel;if(channel.bind(control,{runtime_pid,10001,10001},time_fd)!=s::error::success)return 110;
    ::close(time_fd);
    if(::dup2(descriptors[3],0)!=0||::dup2(descriptors[4],1)!=1||::dup2(descriptors[5],2)!=2)return 111;
    for(std::size_t i{};i<3;++i)::close(descriptors[3+i]);
    w::prepared_backend backend;
    if(!uwvm_communication_prepare(manifest,{spec.request_bytes,spec.response_bytes,64},backend))return 112;
    if(::write(ready,"R",1)!=1)return 113;::close(ready);
    std::array<std::uint8_t,1200> packet{},original{};std::size_t original_size{};std::uint64_t expiry{};
    auto receive=[&](std::uint64_t expected)noexcept
    {
        for(;;)
        {
            if(expiry&&c::now()>=expiry)return false;
            std::size_t size{};auto result=channel.receive(packet,size);
            if(result==s::error::again){pollfd wait{control,POLLIN,0};if(::poll(&wait,1,20)<0&&errno!=EINTR)return false;continue;}
            if(result!=s::error::success||size<a::protocol::header_bytes||size>original.size())return false;
            wire::reader in{std::span{packet}.first(a::protocol::header_bytes)};std::uint64_t magic{},header{},kind{},flags{},ignored{},body_size{},deadline{},status{};
            if(!in.u64(magic)||magic!=a::magic||!in.u64(header)||header!=a::protocol::header_bytes||!in.u64(kind)||kind!=expected||!in.u64(flags)||flags)return false;
            for(std::size_t i{};i<14;++i)if(!in.u64(ignored))return false;
            if(!in.u64(ignored)||ignored||!in.u64(deadline)||!in.u64(body_size)||!in.u64(status)||status||!in.done()||
               body_size!=size-a::protocol::header_bytes||!std::equal(scope.begin(),scope.end(),packet.begin()+32))return false;
            if(expected==a::hello)
            {
                if(deadline<=c::now()||deadline-c::now()>3600000000000ull)return false;expiry=deadline;
                wire::reader body{std::span{packet}.subspan(a::protocol::header_bytes,static_cast<std::size_t>(body_size))};std::string_view name;wire::bytes digest;
                if(!body.text(name)||name!=identity||!body.blob(digest)||!std::ranges::equal(digest,profile_digest))return false;
                for(std::size_t i{};i<7;++i)
                {
                    std::uint64_t role{},device{},inode{};bool writes{};
                    if(!body.u64(role)||role!=i||!body.u64(device)||device!=static_cast<std::uint64_t>(pipe_info[i].st_dev)||
                       !body.u64(inode)||inode!=static_cast<std::uint64_t>(pipe_info[i].st_ino)||!body.boolean(writes)||writes!=(i==0||i==3||i==5))return false;
                }
                std::uint64_t bound{};if(!body.u64(bound)||bound!=stderr_bytes||!body.done())return false;
                std::copy_n(packet.begin(),size,original.begin());original_size=size;
            }
            else
            {
                if(size!=original_size||deadline!=expiry)return false;
                for(std::size_t i{};i<size;++i)if((i<16||i>=24)&&packet[i]!=original[i])return false;
            }
            return true;
        }
    };
    auto reply=[&](std::uint64_t kind)noexcept
    {
        wire::writer patch{std::span{packet}.subspan(16,8)};if(!patch.u64(kind))return false;
        for(;;)
        {
            auto result=channel.send(std::span{packet}.first(a::protocol::header_bytes),std::span{packet}.subspan(a::protocol::header_bytes,original_size-a::protocol::header_bytes));
            if(result==s::error::success)return true;if(result!=s::error::again||c::now()>=expiry)return false;
            pollfd wait{control,POLLOUT,0};if(::poll(&wait,1,20)<0&&errno!=EINTR)return false;
        }
    };
    if(!receive(a::hello)||!reply(a::ready)||!receive(a::activate)||!reply(a::attached)||!receive(a::enable_secure))return 114;
    if(!uwvm_sros_enable(backend.context))return 115;
    std::atomic<int> ended{-1};std::thread rpc{[&]{ended.store(uwvm_communication_serve(backend.context));}};
    rpc.detach();
    // The owner separately confirms process/cgroup cleanup. Returning from this
    // process ends any remaining DDS threads; no timeout fabricates a receipt.
    for(;;)
    {
        if(ended.load()!=-1)::_exit(116);
        if(c::now()>=expiry)::_exit(117);
        std::size_t size{};auto result=channel.receive(packet,size);
        if(result==s::error::again){pollfd wait{control,POLLIN,0};if(::poll(&wait,1,20)<0&&errno!=EINTR)::_exit(118);continue;}
        if(result!=s::error::success||size!=original_size)::_exit(119);
        for(std::size_t i{};i<size;++i)if((i<16||i>=24)&&packet[i]!=original[i])::_exit(119);
        wire::reader in{std::span{packet}.subspan(16,8)};std::uint64_t kind{};
        ::_exit(in.u64(kind)&&kind==a::release?0:119);
    }
}
