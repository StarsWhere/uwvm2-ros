// Private world transaction fragment. Both stable v1 and scene (u2rosv2)
// environments hand off through their explicit process-lifetime adapters.
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2)
::uwvm2::imported::ros::checkpoint::owner ros_handoff_{};
#endif
#if defined(UWVM_IMPORT_ROSV2)
::uwvm2::imported::ros::checkpoint::owner scene_handoff_{};
#endif
[[nodiscard]] bool prepare_current_ros_handoff(llvm_jit_checkpoint_prepare_request const& request)
{
    bool required_v1{}, required_v2{};
    for(auto const& object:saved_.objects)
    {
        if(object.kind==checkpoint_world_data::cp::object_kind::host_resource && object.flags==3u)
        {
            required_v1=required_v1 || object.words[0u]==checkpoint_world_data::cp::builtin_ros_v1_binding_kind;
            required_v2=required_v2 || object.words[0u]==checkpoint_world_data::cp::builtin_ros_v2_binding_kind;
        }
    }
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2) || defined(UWVM_IMPORT_ROSV2)
    namespace ros=::uwvm2::imported::ros::checkpoint;
    ::uwvm2::utils::container::std_vector<ros::member> members;members.reserve(modules_.size());
    auto const epoch=current_runtime_generation();
    if(epoch==0u || epoch==UINT64_MAX)return fail(preparation_status::source_mismatch);
    for(auto const& bound:modules_)
    {
        if(bound.old_actual_id>=g_runtime.modules.size() || bound.new_actual_id>=indirect_dispatch_modules_.size())
            return fail(preparation_status::source_mismatch);
        auto const& old=g_runtime.modules.index_unchecked(bound.old_actual_id);
        auto& next=indirect_dispatch_modules_.index_unchecked(bound.new_actual_id);
        if(!old.runtime_module || next.runtime_module!=bound.actual || !old.llvm_jit_full_publication ||
           old.llvm_jit_full_publication->source->actual_validated_file(bound.old_actual_id,epoch,old.runtime_module)==nullptr)
            return fail(preparation_status::source_mismatch);
        next.ros_authority_retired=old.ros_authority_retired;
        members.push_back({old.runtime_module,bound.actual,epoch,epoch+1u,
            {reinterpret_cast<char const*>(bound.file->module_name.data()),bound.file->module_name.size()},old.ros_authority_retired,bound.old_actual_id});
    }
    ::uwvm2::utils::container::std_vector<ros::environment_owner> recorded_v1{},recorded_v2{};
    for(auto const& env:request.recorded_ros_environments)
    {
        if(!env || env->recording!=saved_.recording_id || !::uwvm2::runtime::diagnostic::snapshot_ros::valid(*env))
            return fail(preparation_status::unavailable_adapter);
        if(env->backend==1 || env->backend==2)recorded_v1.push_back(env);
        else if(env->backend==3)recorded_v2.push_back(env);
        else return fail(preparation_status::unavailable_adapter);
    }
    if(required_v1)
    {
# if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2)
        if(request.environment_source==llvm_jit_checkpoint_environment_source::recorded)
        {
            auto prepare=ros::prepare_recorded_hook.load(::std::memory_order_acquire);
            unsigned expected{},present{};
            for(auto const& object:saved_.objects)
                if(object.kind==checkpoint_world_data::cp::object_kind::host_resource && object.flags==3u &&
                   object.words[0u]==checkpoint_world_data::cp::builtin_ros_v1_binding_kind)
                    expected|=object.words[1u]<=2u?1u:2u;
            for(auto const& env:recorded_v1)
            {
                auto bit=1u<<(env->backend-1u);if(present&bit)return fail(preparation_status::unavailable_adapter);present|=bit;
            }
            if(present!=expected || !prepare || prepare(members,recorded_v1,ros_handoff_)!=ros::status::ready)
                return fail(preparation_status::unavailable_adapter);
        }
        else
        {
            if(request.environment_source!=llvm_jit_checkpoint_environment_source::current)
                return fail(preparation_status::unavailable_adapter);
            auto prepare=ros::prepare_hook.load(::std::memory_order_acquire);
            if(!prepare || prepare(members,ros_handoff_)!=ros::status::ready)return fail(preparation_status::unavailable_adapter);
        }
        if(!ros_handoff_ || !ros_handoff_->current())return fail(preparation_status::unavailable_adapter);
# else
        return fail(preparation_status::unavailable_adapter);
# endif
    }
    else if(!recorded_v1.empty())return fail(preparation_status::unavailable_adapter);

    if(required_v2)
    {
# if defined(UWVM_IMPORT_ROSV2)
        if(request.environment_source==llvm_jit_checkpoint_environment_source::recorded)
        {
            auto prepare_scene=ros::prepare_recorded_scene_hook.load(::std::memory_order_acquire);
            if(recorded_v2.size()!=1u || !prepare_scene || prepare_scene(members,recorded_v2,scene_handoff_)!=ros::status::ready)
                return fail(preparation_status::unavailable_adapter);
        }
        else
        {
            if(request.environment_source!=llvm_jit_checkpoint_environment_source::current)
                return fail(preparation_status::unavailable_adapter);
            auto prepare_scene=ros::prepare_scene_hook.load(::std::memory_order_acquire);
            if(!prepare_scene || prepare_scene(members,scene_handoff_)!=ros::status::ready)
                return fail(preparation_status::unavailable_adapter);
        }
        if(!scene_handoff_ || !scene_handoff_->current())return fail(preparation_status::unavailable_adapter);
# else
        return fail(preparation_status::unavailable_adapter);
# endif
    }
    else if(!recorded_v2.empty())return fail(preparation_status::unavailable_adapter);
    return true;
#else
    return (!required_v1 && !required_v2 && request.recorded_ros_environments.empty()) || fail(preparation_status::unavailable_adapter);
#endif
}
[[nodiscard]] bool current_ros_handoff() const noexcept
{
    bool ok{true};
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2)
    ok = ok && (!ros_handoff_ || ros_handoff_->current());
#endif
#if defined(UWVM_IMPORT_ROSV2)
    ok = ok && (!scene_handoff_ || scene_handoff_->current());
#endif
    return ok;
}
[[nodiscard]] bool publish_current_ros_handoff() noexcept
{
#if defined(UWVM_IMPORT_ROS1) || defined(UWVM_IMPORT_ROS2)
    if(ros_handoff_ && !ros_handoff_->publish())return false;
#endif
#if defined(UWVM_IMPORT_ROSV2)
    if(scene_handoff_ && !scene_handoff_->publish())return false;
#endif
    return true;
}
