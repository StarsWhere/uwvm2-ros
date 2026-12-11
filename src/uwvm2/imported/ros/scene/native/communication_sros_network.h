/** Fixed, isolated SROS profile for the separately provisioned worker only. */
#pragma once
#include "communication_network.h"
#include <arpa/inet.h>
#include <linux/capability.h>
#include <linux/nsfs.h>
#include <linux/sched.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>

namespace uwvm2::imported::ros::scene::communication::ros2
{
#if defined(__linux__)
    class sros_network final:public network_policy
    {
        pid_t process_{::getpid()};dev_t device_{};ino_t inode_{};std::uint32_t domain_{};int initial_namespace_{-1};bool installed_{};
        // Matches the fixed scenario-sros-loopback profile in the guest image.
        inline static constexpr char xml_[]=R"xml(<?xml version="1.0" encoding="UTF-8"?>
<profiles xmlns="http://www.eprosima.com/XMLSchemas/fastRTPS_Profiles">
  <transport_descriptors>
    <transport_descriptor>
      <transport_id>scenario_loopback</transport_id><type>UDPv4</type>
      <maxInitialPeersRange>16</maxInitialPeersRange>
      <interfaceWhiteList><address>127.0.0.1</address></interfaceWhiteList>
    </transport_descriptor>
  </transport_descriptors>
  <participant profile_name="scenario_loopback_only" is_default_profile="true">
    <rtps>
      <defaultUnicastLocatorList><locator><udpv4><address>127.0.0.1</address></udpv4></locator></defaultUnicastLocatorList>
      <builtin>
        <metatrafficUnicastLocatorList><locator><udpv4><address>127.0.0.1</address></udpv4></locator></metatrafficUnicastLocatorList>
        <initialPeersList><locator><udpv4><address>127.0.0.1</address></udpv4></locator></initialPeersList>
        <avoid_builtin_multicast>true</avoid_builtin_multicast>
      </builtin>
      <userTransports><transport_id>scenario_loopback</transport_id></userTransports><useBuiltinTransports>false</useBuiltinTransports>
    </rtps>
  </participant>
</profiles>)xml";
        static bool equal(char const* key,char const* value)noexcept
        {auto actual=std::getenv(key);return actual&&std::strcmp(actual,value)==0;}
        bool namespace_valid()const noexcept
        {
            struct stat current{},init{};
            if(initial_namespace_<3||::ioctl(initial_namespace_,NS_GET_NSTYPE)!=CLONE_NEWNET||
               ::stat("/proc/self/ns/net",&current)||::fstat(initial_namespace_,&init)||
               current.st_dev!=device_||current.st_ino!=inode_||
               (current.st_dev==init.st_dev&&current.st_ino==init.st_ino))return false;
            auto read=[](char const* path,char* out,std::size_t capacity,std::size_t& length)noexcept
            {
                int fd=::open(path,O_RDONLY|O_CLOEXEC);if(fd<0)return false;length=0;
                while(length<capacity)
                {auto n=::read(fd,out+length,capacity-length);if(n<0&&errno==EINTR)continue;if(n<0){::close(fd);return false;}if(!n)break;length+=static_cast<std::size_t>(n);}
                ::close(fd);return length&&length<capacity;
            };
            char buffer[16384];std::size_t length{};
            if(!read("/proc/self/net/dev",buffer,sizeof(buffer),length))return false;
            std::string_view lines{buffer,length};auto first=lines.find('\n');if(first==lines.npos)return false;lines.remove_prefix(first+1);
            first=lines.find('\n');if(first==lines.npos)return false;lines.remove_prefix(first+1);
            bool saw_loopback{};
            while(!lines.empty())
            {
                auto end=lines.find('\n');if(end==lines.npos)return false;auto line=lines.substr(0,end);lines.remove_prefix(end+1);
                auto colon=line.find(':');if(colon==line.npos)return false;auto name=line.substr(0,colon);
                while(!name.empty()&&(name.front()==' '||name.front()=='\t'))name.remove_prefix(1);
                while(!name.empty()&&(name.back()==' '||name.back()=='\t'))name.remove_suffix(1);
                if(name!="lo"||saw_loopback)return false;saw_loopback=true;
            }
            if(!saw_loopback||!read("/proc/self/net/route",buffer,sizeof(buffer),length))return false;
            std::string_view routes{buffer,length};auto header=routes.find('\n');
            // A freshly provisioned loopback namespace needs no IPv4 main-table route.
            return header!=routes.npos&&header+1==routes.size();
        }
        static bool unprivileged()noexcept
        {
            if(::getuid()!=10009||::geteuid()!=10009||::getgid()!=10009||::getegid()!=10009||::getgroups(0,nullptr)!=0||::prctl(PR_GET_NO_NEW_PRIVS,0,0,0,0)!=1)return false;
            __user_cap_header_struct header{_LINUX_CAPABILITY_VERSION_3,0};__user_cap_data_struct data[2]{};
            if(::syscall(SYS_capget,&header,data))return false;
            for(auto const& value:data)if(value.effective||value.permitted||value.inheritable)return false;
            return true;
        }
        static bool credentials()noexcept
        {
            constexpr auto directory="/run/wros/dds/app/enclaves/wros/application";
            int dir=::open(directory,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);if(dir<0)return false;
            bool good=true;
            for(auto name:{"cert.pem","key.pem","identity_ca.cert.pem","permissions_ca.cert.pem","permissions.p7s","governance.p7s"})
            {
                int fd=::openat(dir,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);struct stat info{};
                if(fd<0||::fstat(fd,&info)||!S_ISREG(info.st_mode)||info.st_uid!=0||info.st_gid!=10009||
                   (info.st_mode&0777)!=0440||info.st_size<=0||info.st_size>1048576)good=false;
                if(fd>=0)::close(fd);if(!good)break;
            }
            ::close(dir);return good;
        }
    public:
        static bool preflight(std::uint64_t device,std::uint64_t inode,int initial_namespace)noexcept
        {
            if(!device||!inode)return false;
            sros_network check;check.device_=device;check.inode_=inode;check.initial_namespace_=initial_namespace;
            return unprivileged()&&check.namespace_valid()&&credentials();
        }
        bool valid()const noexcept override
        {
            if(!installed_||process_!=::getpid()||!unprivileged()||!namespace_valid()||!credentials())return false;
            auto const& qos=eprosima::fastdds::dds::DomainParticipantFactory::get_instance()->get_default_participant_qos();
            if(qos.transport().use_builtin_transports||qos.transport().user_transports.size()!=1)return false;
            auto udp=std::dynamic_pointer_cast<eprosima::fastdds::rtps::UDPv4TransportDescriptor>(qos.transport().user_transports[0]);
            return udp&&udp->interfaceWhiteList.size()==1&&udp->interfaceWhiteList[0]=="127.0.0.1"&&
                equal("RMW_IMPLEMENTATION","rmw_fastrtps_cpp")&&equal("ROS_SECURITY_ENABLE","true")&&
                equal("ROS_SECURITY_STRATEGY","Enforce")&&equal("ROS_SECURITY_KEYSTORE","/run/wros/dds/app")&&
                equal("ROS_AUTOMATIC_DISCOVERY_RANGE","SYSTEM_DEFAULT")&&equal("SKIP_DEFAULT_XML","1")&&
                equal("RMW_FASTRTPS_PUBLICATION_MODE","SYNCHRONOUS")&&!std::getenv("ROS_SECURITY_ENCLAVE_OVERRIDE")&&
                !std::getenv("FASTDDS_DEFAULT_PROFILES_FILE")&&!std::getenv("FASTRTPS_DEFAULT_PROFILES_FILE")&&
                !std::getenv("ROS_STATIC_PEERS")&&!std::getenv("ROS_DISCOVERY_SERVER")&&!std::getenv("ROS_SUPER_CLIENT")&&
                !std::getenv("FASTDDS_ENVIRONMENT_FILE")&&!std::getenv("FASTDDS_BUILTIN_TRANSPORTS")&&
                !std::getenv("RMW_FASTRTPS_USE_QOS_FROM_XML")&&!std::getenv("ROS_LOCALHOST_ONLY");
        }
        bool permits_profile(transport kind,std::uint32_t domain,std::string_view enclave)const noexcept override
        {return kind==transport::sros2_isolated&&domain==domain_&&enclave=="/wros/application"&&valid();}
        static std::shared_ptr<sros_network> install(std::uint64_t device,std::uint64_t inode,int initial_namespace,std::uint32_t domain)
        {
            if(!device||!inode||domain<1||domain>100)return {};
            static std::mutex mutex;static std::shared_ptr<sros_network> installed;std::lock_guard lock{mutex};
            if(installed)return installed->device_==device&&installed->inode_==inode&&installed->domain_==domain&&installed->valid()?installed:nullptr;
            auto value=::uwvm2::utils::container::make_shared<sros_network>();value->device_=device;value->inode_=inode;value->initial_namespace_=initial_namespace;value->domain_=domain;
            if(!unprivileged()||!value->namespace_valid()||!credentials())return {};
            for(auto const& context:rclcpp::get_contexts())if(context&&context->is_valid())return {};
            for(auto key:{"FASTDDS_DEFAULT_PROFILES_FILE","FASTRTPS_DEFAULT_PROFILES_FILE","ROS_STATIC_PEERS","ROS_DISCOVERY_SERVER",
                          "ROS_SUPER_CLIENT","FASTDDS_ENVIRONMENT_FILE","FASTDDS_BUILTIN_TRANSPORTS","ROS_SECURITY_ENCLAVE_OVERRIDE",
                          "ROS_LOCALHOST_ONLY","RMW_FASTRTPS_USE_QOS_FROM_XML"})if(std::getenv(key))return {};
            auto factory=eprosima::fastdds::dds::DomainParticipantFactory::get_instance();
            for(unsigned i{};i<=232;++i)if(!factory->lookup_participants(i).empty())return {};
            if(factory->load_XML_profiles_string(xml_,sizeof(xml_)-1)!=eprosima::fastrtps::types::ReturnCode_t::RETCODE_OK)return {};
            if(::setenv("RMW_IMPLEMENTATION","rmw_fastrtps_cpp",1)||::setenv("ROS_AUTOMATIC_DISCOVERY_RANGE","SYSTEM_DEFAULT",1)||
               ::setenv("SKIP_DEFAULT_XML","1",1)||::setenv("RMW_FASTRTPS_PUBLICATION_MODE","SYNCHRONOUS",1)||
               ::setenv("ROS_SECURITY_ENABLE","true",1)||::setenv("ROS_SECURITY_STRATEGY","Enforce",1)||
               ::setenv("ROS_SECURITY_KEYSTORE","/run/wros/dds/app",1))return {};
            factory->load_profiles();auto qos=factory->get_default_participant_qos();
            qos.wire_protocol().builtin.metatrafficMulticastLocatorList.clear();
            if(factory->set_default_participant_qos(qos)!=eprosima::fastrtps::types::ReturnCode_t::RETCODE_OK)return {};
            value->installed_=true;if(!value->valid())return {};
            installed=value;return value;
        }
    };
#endif
}
