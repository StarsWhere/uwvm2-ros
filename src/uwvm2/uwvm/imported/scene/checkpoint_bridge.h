// SPDX-License-Identifier: Apache-2.0
#pragma once
#if defined(UWVM_IMPORT_ROSV2)
#ifndef UWVM_MODULE
#include "storage.h"
#include <uwvm2/imported/ros/common/checkpoint.h>
#include <uwvm2/utils/container/unique.h>
#endif

namespace uwvm2::uwvm::imported::scene
{
    namespace scene_model=::uwvm2::imported::ros::scene;

    [[nodiscard]] inline ::uwvm2::imported::ros::checkpoint::status build_scene_checkpoint_data(
        ::std::span<::uwvm2::imported::ros::checkpoint::source_member const> members,
        ::std::array<::std::byte,16u> const& recording,
        ::uwvm2::imported::ros::checkpoint::environment_owner& output) noexcept
    {
        namespace cp=::uwvm2::imported::ros::checkpoint;
        try
        {
            if(members.empty())return cp::status::malformed;
            ::uwvm2::utils::container::std_set<void const*,::std::less<>> identities;
            ::uwvm2::utils::container::std_set<::std::uint64_t> numbers;
            ::uwvm2::utils::container::std_set<::std::string_view> names;
            for(auto const& source:members)
                if(!source.instance||!source.epoch||source.epoch!=members.front().epoch||
                   !identities.insert(source.instance).second||!numbers.insert(source.module).second||
                   !names.insert(source.name).second)
                    return cp::status::malformed;
            ::uwvm2::utils::container::std_map<::uwvm2::utils::container::std_string,
                ::uwvm2::utils::container::std_string,::std::less<>> memberships;
            ::uwvm2::utils::container::std_vector<scene_model::deployment::checkpoint_env_snapshot> envs;
            auto const rc=configuration.copy_checkpoint_environments(members.front().epoch,memberships,envs);
            if(rc==1)return cp::status::stale;
            if(rc==2)return cp::status::unsupported;
            if(rc!=0)return cp::status::allocation_failed;
            auto env=::uwvm2::utils::container::make_shared<cp::data::environment>();
            env->recording=recording;env->backend=3u;
            using key_type=::std::pair<unsigned,::uwvm2::utils::container::std_string>;
            ::uwvm2::utils::container::std_map<key_type,::uwvm2::utils::container::std_vector<cp::source_member>> groups;
            for(auto const& source:members)
            {
                auto owner=memberships.find(source.name);
                bool known_env{};
                if(owner!=memberships.end())
                    for(auto const& e:envs)if(e.name==owner->second){known_env=true;break;}
                if(known_env)groups[{2u,owner->second}].push_back(source);
                else groups[{0u,::uwvm2::utils::container::std_string{}}].push_back(source);
            }
            for(auto& [key,sources]:groups)
            {
                ::std::sort(sources.begin(),sources.end(),[](auto const& a,auto const& b){return a.module<b.module;});
                cp::data::group group{};
                group.scope=static_cast<::std::uint8_t>(key.first);group.name=key.second;
                if(key.first==2u)
                {
                    scene_model::deployment::checkpoint_env_snapshot const* found{};
                    for(auto const& e:envs)if(e.name==key.second){found=::std::addressof(e);break;}
                    if(!found)return cp::status::stale;
                    group.enabled=true;group.alive=found->alive;
                    group.registered=found->registered;group.session_present=found->registered;
                    for(auto const& source:sources)
                        group.members.push_back({source.module,::uwvm2::utils::container::std_string{source.name},group.registered,source.retired});
                    for(auto const& [iname,iexp]:found->interfaces)
                        group.interfaces.push_back({iname,::uwvm2::utils::container::concat(iexp)});
                    for(auto const& g:found->grants)
                    {
                        cp::data::capability c{};
                        c.alias=g.alias;
                        c.operation=::uwvm2::utils::container::std_string{scene_model::purpose_names[static_cast<::std::size_t>(g.kind)]};
                        c.resource=g.resource;c.type=g.binding;c.revoked=g.revoked;
                        c.limits.push_back({"uncertain",g.uncertain?"1":"0"});
                        c.accounting={g.open_handles,g.calls_limit,g.bytes_limit,g.calls_used,0u,g.bytes_used,0u,
                            g.window_ns,g.admissions,g.refused,g.limited_calls?1u:0u,g.limited_bytes?1u:0u,0u};
                        group.capabilities.push_back(::std::move(c));
                    }
                    if(group.session_present)
                    {
                        auto const gen32=static_cast<::std::uint32_t>(found->generation)?static_cast<::std::uint32_t>(found->generation):1u;
                        for(auto const& h:found->handles)
                            group.handles.push_back({static_cast<::std::uint32_t>(h.id),gen32,h.alias,true,false});
                    }
                }
                else
                {
                    for(auto const& source:sources)
                        group.members.push_back({source.module,::uwvm2::utils::container::std_string{source.name},false,source.retired});
                }
                env->groups.push_back(::std::move(group));
            }
            output=::std::move(env);return cp::status::ready;
        }
        catch(...){return cp::status::allocation_failed;}
    }

    inline ::uwvm2::imported::ros::checkpoint::status capture_scene_checkpoint_environment(
        ::std::span<::uwvm2::imported::ros::checkpoint::source_member const> members,
        ::std::array<::std::byte,16u> const& recording,unsigned backends,
        ::uwvm2::utils::container::std_vector<::uwvm2::imported::ros::checkpoint::environment_owner>& output) noexcept
    {
        namespace cp=::uwvm2::imported::ros::checkpoint;
        if(backends!=4u)return cp::status::malformed;
        cp::environment_owner env{};
        auto status=build_scene_checkpoint_data(members,recording,env);
        if(status!=cp::status::ready)return status;
        try{output.push_back(::std::move(env));return cp::status::ready;}
        catch(...){return cp::status::allocation_failed;}
    }

    class scene_environment_handoff final : public ::uwvm2::imported::ros::checkpoint::handoff
    {
        using cp_status=::uwvm2::imported::ros::checkpoint::status;
        ::std::uint64_t previous_epoch_{},replacement_epoch_{};
        ::uwvm2::utils::container::std_vector<::std::pair<scene_model::caller,scene_model::caller>> mapping_{};
        bool recorded_{},published_{};
        ::uwvm2::utils::container::std_map<::uwvm2::utils::container::std_string,
            ::uwvm2::utils::container::std_vector<scene_model::handle>,::std::less<>> recorded_handles_{};
    public:
        [[nodiscard]] cp_status prepare(::std::span<::uwvm2::imported::ros::checkpoint::member const> members,
            ::std::span<::uwvm2::imported::ros::checkpoint::environment_owner const> saved={})
        {
            namespace cp=::uwvm2::imported::ros::checkpoint;
            if(members.empty())return cp_status::malformed;
            previous_epoch_=members.front().previous_epoch;
            replacement_epoch_=members.front().replacement_epoch;
            if(!previous_epoch_||!replacement_epoch_||previous_epoch_==replacement_epoch_)return cp_status::malformed;
            mapping_.reserve(members.size());
            ::uwvm2::utils::container::std_vector<cp::source_member> sources;
            sources.reserve(members.size());
            for(auto const& m:members)
            {
                if(!m.previous||!m.replacement||m.previous_epoch!=previous_epoch_||m.replacement_epoch!=replacement_epoch_)
                    return cp_status::malformed;
                mapping_.push_back({{m.previous,m.previous_epoch},{m.replacement,m.replacement_epoch}});
                if(m.module_id!=UINT64_MAX)
                    sources.push_back({m.previous,m.previous_epoch,m.module_id,m.module,m.authority_retired});
            }
            if(!configuration.checkpoint_current_valid(previous_epoch_))return cp_status::stale;
            if(!saved.empty())
            {
                if(saved.size()!=1u||!saved[0]||saved[0]->backend!=3u||sources.size()!=members.size())
                    return cp_status::malformed;
                cp::environment_owner current_env{};
                auto snap=build_scene_checkpoint_data(sources,saved[0]->recording,current_env);
                if(snap!=cp_status::ready||!current_env)return snap;
                if(saved[0]->groups.size()!=current_env->groups.size())return cp_status::stale;
                for(::std::size_t i{};i<saved[0]->groups.size();++i)
                {
                    auto const& g_saved=saved[0]->groups[i];
                    auto const& g_now=current_env->groups[i];
                    if(g_saved.scope!=g_now.scope||g_saved.name!=g_now.name||g_saved.enabled!=g_now.enabled||
                       g_saved.members.size()!=g_now.members.size()||g_saved.interfaces!=g_now.interfaces||
                       g_saved.capabilities.size()!=g_now.capabilities.size())
                        return cp_status::stale;
                    for(::std::size_t k{};k<g_saved.members.size();++k)
                        if(g_saved.members[k].module!=g_now.members[k].module||g_saved.members[k].name!=g_now.members[k].name)
                            return cp_status::stale;
                    for(::std::size_t k{};k<g_saved.capabilities.size();++k)
                        if(g_saved.capabilities[k].alias!=g_now.capabilities[k].alias||
                           g_saved.capabilities[k].operation!=g_now.capabilities[k].operation||
                           g_saved.capabilities[k].resource!=g_now.capabilities[k].resource)
                            return cp_status::stale;
                    if(g_saved.scope==2u)
                    {
                        auto& vec=recorded_handles_[g_saved.name];
                        for(auto const& h:g_saved.handles)if(h.active&&!h.retired)vec.push_back(h.slot);
                    }
                }
                recorded_=true;
            }
            return cp_status::ready;
        }
        [[nodiscard]] bool current() noexcept override
        {
            return !published_&&configuration.checkpoint_current_valid(previous_epoch_);
        }
        [[nodiscard]] bool publish() noexcept override
        {
            if(published_)return false;
            if(!configuration.checkpoint_publish_handoff(previous_epoch_,replacement_epoch_,mapping_,
                recorded_?&recorded_handles_:nullptr))return false;
            published_=true;return true;
        }
    };

    inline ::uwvm2::imported::ros::checkpoint::status prepare_current_scene_handoff(
        ::std::span<::uwvm2::imported::ros::checkpoint::member const> members,
        ::uwvm2::imported::ros::checkpoint::owner& output) noexcept
    {
        namespace cp=::uwvm2::imported::ros::checkpoint;
        if(output)return cp::status::malformed;
        try
        {
            auto next=::uwvm2::utils::container::make_unique<scene_environment_handoff>();
            auto status=next->prepare(members);
            if(status==cp::status::ready)output=::std::move(next);
            return status;
        }
        catch(...){return cp::status::allocation_failed;}
    }

    inline ::uwvm2::imported::ros::checkpoint::status prepare_recorded_scene_handoff(
        ::std::span<::uwvm2::imported::ros::checkpoint::member const> members,
        ::std::span<::uwvm2::imported::ros::checkpoint::environment_owner const> saved,
        ::uwvm2::imported::ros::checkpoint::owner& output) noexcept
    {
        namespace cp=::uwvm2::imported::ros::checkpoint;
        if(output||saved.empty())return cp::status::malformed;
        try
        {
            auto next=::uwvm2::utils::container::make_unique<scene_environment_handoff>();
            auto status=next->prepare(members,saved);
            if(status==cp::status::ready)output=::std::move(next);
            return status;
        }
        catch(...){return cp::status::allocation_failed;}
    }
}
#endif
