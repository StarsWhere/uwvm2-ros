/** WrosDeployer driver entry. The signed driver supplies its ROS/device backend. */
#pragma once
#include <uwvm2/imported/ros/scene/attachment_tls.h>
#include <uwvm2/imported/ros/scene/platform_agibot_driver.h>
#include <uwvm2/imported/ros/scene/provider_bootstrap_receiver.h>
#include <chrono>
#include <thread>
#include <vector>
#include "agibot_transfer.h"

namespace uwvm2::imported::ros::scene::agibot
{
    using driver_error=drivers::error;
    inline std::uint64_t monotonic_ns() noexcept
    {
        timespec t{};
        if(clock_gettime(CLOCK_MONOTONIC,&t)!=0)return 0;
        return std::uint64_t(t.tv_sec)*1000000000u+std::uint64_t(t.tv_nsec);
    }
    /** Backend methods execute synchronously and honor their absolute deadline.
     * For motion, arm_device_watchdog must establish an independent receiver-side
     * stop and admit the calibrated command envelope before any hardware write.
     * The guard stays active if the VM or the provider is killed. */
    template<class Backend>
    int serve(int courier,drivers::credentials supervisor,endpoint const& expected,Backend& backend,std::size_t large_limit=0)
    {
        namespace proto=drivers::protocol;
        namespace bootstrap=provider_bootstrap;
        bootstrap::descriptors descriptors;
        bootstrap::record config;
        auto admission=bootstrap::receive(courier,{supervisor.pid,supervisor.uid,supervisor.gid},5000000000ull,descriptors,config);
        if(admission!=bootstrap::receive_status::success)return 13;
        auto const& binding=config.bound;
        if(binding.contract!=expected.digest)return 13;
        attachment_tls::channel channel;
        if(channel.bind(descriptors.carrier(),{config.peer.pid,config.peer.uid,config.peer.gid},descriptors.identity(),
           attachment_tls::purpose::driver,binding.deployment,binding.vm,binding.module,binding.driver,binding.session,
           binding.contract,proto::header_bytes+std::max(config.request_bytes,config.response_bytes),true,descriptors.clock())!=driver_error::success)return 13;
        descriptors.reset();
        std::vector<std::uint8_t> input(proto::header_bytes+config.request_bytes),output(config.response_bytes);
        bool greeted{},armed{};
        transfer large;
        struct stop_guard {Backend& backend;bool& armed;~stop_guard(){if(armed)backend.safe_stop();}} guard{backend,armed};
        std::uint64_t last{},motion_until{};
        for(;;)
        {
            auto now=monotonic_ns();
            if(!now || now>=config.session_until_ns)return 110;
            if(armed && now>=motion_until){backend.safe_stop();armed=false;}
            std::size_t used{};
            auto received=channel.receive(input,used);
            if(received==driver_error::again){std::this_thread::sleep_for(std::chrono::microseconds(50));continue;}
            if(received!=driver_error::success)return 13;
            proto::header h{};wire::bytes data;
            if(!proto::decode(std::span{input}.first(used),h,data)||h.bound!=binding||h.status)return 13;
            std::size_t length{};
            auto send_until=config.session_until_ns;
            if(h.type==proto::kind::hello)
            {
                if(greeted||h.sequence||h.deadline||!data.empty())return 13;
                greeted=true;h.type=proto::kind::ready;
            }
            else if(h.type==proto::kind::release)
            {
                return greeted&&data.empty()?0:13;
            }
            else
            {
                now=monotonic_ns();
                if(!greeted||h.type!=proto::kind::request||h.sequence<=last||h.deadline<=now||
                   h.deadline>config.session_until_ns||h.deadline-now>config.request_ns||
                   !valid_packet(expected,false,data))return 13;
                last=h.sequence;
                send_until=h.deadline;
                if(expected.motion)
                {
                    if(!backend.arm_device_watchdog(data,h.deadline))return 13;
                    armed=true;motion_until=h.deadline;
                }
                if(pages::tagged(data))
                {
                    pages::part page{};
                    if(!pages::parse(data,false,page) ||
                       !large.exchange(expected,page,output,length,now,h.deadline,large_limit,backend))return 13;
                }
                else
                {
                    auto result=backend.transact(data,output,length,h.deadline);
                    if(result!=0 || length>output.size() || !valid_payload(expected,true,std::span{output}.first(length)))return 13;
                }
                h.type=proto::kind::result;
            }
            std::array<std::uint8_t,proto::header_bytes> header{};
            if(!proto::encode(h,length,header))return 13;
            for(;;)
            {
                if(monotonic_ns()>=send_until)return 110;
                auto sent=channel.send(header,std::span{output}.first(length));
                if(sent==driver_error::success)break;
                if(sent!=driver_error::again)return 13;
                std::this_thread::yield();
            }
        }
    }
}
