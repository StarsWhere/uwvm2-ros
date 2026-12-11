    inline constexpr std::string_view abb_child="uwvm_ros_v2.platform_extension.abb.v1";
    struct abb_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr abb_profile abb_profiles[]{
        {"abb_robot_driver@0.5.0",0x03fa9da9u,0x000500u,1u},
        {"abb_ros2@1.0.0",0x4468c834u,0x010000u,2u},
    };
    inline constexpr abb_profile const* find_abb_profile(std::string_view name) noexcept
    {
        for(auto const& p:abb_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto abb_default=find_abb_profile("abb_robot_driver@0.5.0")->id;
    inline constexpr std::uint32_t abb_version_of(std::uint32_t id) noexcept { for(auto const& p:abb_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view leju_child="uwvm_ros_v2.platform_extension.leju.v1";
    struct leju_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr leju_profile leju_profiles[]{
        {"kuavo-ros2@1.0.0",0xb3f6ff6bu,0x010000u,2u},
        {"kuavo@1.0.0",0x679adf20u,0x010000u,1u},
    };
    inline constexpr leju_profile const* find_leju_profile(std::string_view name) noexcept
    {
        for(auto const& p:leju_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto leju_default=find_leju_profile("kuavo@1.0.0")->id;
    inline constexpr std::uint32_t leju_version_of(std::uint32_t id) noexcept { for(auto const& p:leju_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view limx_child="uwvm_ros_v2.platform_extension.limx.v1";
    struct limx_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr limx_profile limx_profiles[]{
        {"limxsdk-ros2@1.0.0",0xc44ae791u,0x010000u,2u},
        {"limxsdk@1.0.0",0x4e4d7b72u,0x010000u,1u},
    };
    inline constexpr limx_profile const* find_limx_profile(std::string_view name) noexcept
    {
        for(auto const& p:limx_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto limx_default=find_limx_profile("limxsdk@1.0.0")->id;
    inline constexpr std::uint32_t limx_version_of(std::uint32_t id) noexcept { for(auto const& p:limx_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view nvidia_child="uwvm_ros_v2.platform_extension.nvidia.v1";
    struct nvidia_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr nvidia_profile nvidia_profiles[]{
        {"isaac-nova@3.1.0",0xf7b0cee7u,0x030100u,2u},
    };
    inline constexpr nvidia_profile const* find_nvidia_profile(std::string_view name) noexcept
    {
        for(auto const& p:nvidia_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto nvidia_default=find_nvidia_profile("isaac-nova@3.1.0")->id;
    inline constexpr std::uint32_t nvidia_version_of(std::uint32_t id) noexcept { for(auto const& p:nvidia_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view nvidia_groot_child="uwvm_ros_v2.platform_extension.nvidia-groot.v1";
    struct nvidia_groot_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr nvidia_groot_profile nvidia_groot_profiles[]{
        {"groot@1.0.0",0xc8a240f5u,0x010000u,0u},
    };
    inline constexpr nvidia_groot_profile const* find_nvidia_groot_profile(std::string_view name) noexcept
    {
        for(auto const& p:nvidia_groot_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto nvidia_groot_default=find_nvidia_groot_profile("groot@1.0.0")->id;
    inline constexpr std::uint32_t nvidia_groot_version_of(std::uint32_t id) noexcept { for(auto const& p:nvidia_groot_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view nvidia_isaac_ros_child="uwvm_ros_v2.platform_extension.nvidia-isaac-ros.v1";
    struct nvidia_isaac_ros_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr nvidia_isaac_ros_profile nvidia_isaac_ros_profiles[]{
        {"isaac-ros@3.1.0",0xc24c1a3bu,0x030100u,2u},
    };
    inline constexpr nvidia_isaac_ros_profile const* find_nvidia_isaac_ros_profile(std::string_view name) noexcept
    {
        for(auto const& p:nvidia_isaac_ros_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto nvidia_isaac_ros_default=find_nvidia_isaac_ros_profile("isaac-ros@3.1.0")->id;
    inline constexpr std::uint32_t nvidia_isaac_ros_version_of(std::uint32_t id) noexcept { for(auto const& p:nvidia_isaac_ros_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view nvidia_isaac_sim_child="uwvm_ros_v2.platform_extension.nvidia-isaac-sim.v1";
    struct nvidia_isaac_sim_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr nvidia_isaac_sim_profile nvidia_isaac_sim_profiles[]{
        {"isaac-sim@4.2.0",0xe7882860u,0x040200u,2u},
    };
    inline constexpr nvidia_isaac_sim_profile const* find_nvidia_isaac_sim_profile(std::string_view name) noexcept
    {
        for(auto const& p:nvidia_isaac_sim_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto nvidia_isaac_sim_default=find_nvidia_isaac_sim_profile("isaac-sim@4.2.0")->id;
    inline constexpr std::uint32_t nvidia_isaac_sim_version_of(std::uint32_t id) noexcept { for(auto const& p:nvidia_isaac_sim_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view pal_child="uwvm_ros_v2.platform_extension.pal.v1";
    struct pal_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr pal_profile pal_profiles[]{
        {"pal_msgs@0.15.0",0xc8fda225u,0x000f00u,1u},
        {"pal_msgs_ros2@2.0.0",0xbd893d9eu,0x020000u,2u},
    };
    inline constexpr pal_profile const* find_pal_profile(std::string_view name) noexcept
    {
        for(auto const& p:pal_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto pal_default=find_pal_profile("pal_msgs@0.15.0")->id;
    inline constexpr std::uint32_t pal_version_of(std::uint32_t id) noexcept { for(auto const& p:pal_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view realman_child="uwvm_ros_v2.platform_extension.realman.v1";
    struct realman_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr realman_profile realman_profiles[]{
        {"rm_ros2@2.2.0",0x6a9d0867u,0x020200u,2u},
    };
    inline constexpr realman_profile const* find_realman_profile(std::string_view name) noexcept
    {
        for(auto const& p:realman_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto realman_default=find_realman_profile("rm_ros2@2.2.0")->id;
    inline constexpr std::uint32_t realman_version_of(std::uint32_t id) noexcept { for(auto const& p:realman_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view robotis_child="uwvm_ros_v2.platform_extension.robotis.v1";
    struct robotis_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr robotis_profile robotis_profiles[]{
        {"turtlebot3-ros2@2.2.6",0x7847fb3cu,0x020206u,2u},
        {"turtlebot3@1.2.6",0x0a202beeu,0x010206u,1u},
    };
    inline constexpr robotis_profile const* find_robotis_profile(std::string_view name) noexcept
    {
        for(auto const& p:robotis_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto robotis_default=find_robotis_profile("turtlebot3@1.2.6")->id;
    inline constexpr std::uint32_t robotis_version_of(std::uint32_t id) noexcept { for(auto const& p:robotis_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view ros_child="uwvm_ros_v2.platform_extension.ros.v1";
    struct ros_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr ros_profile ros_profiles[]{
        {"common@2.0.0",0x940c07fau,0x020000u,3u},
        {"ros1@1.15.0",0xb89d7289u,0x010f00u,1u},
    };
    inline constexpr ros_profile const* find_ros_profile(std::string_view name) noexcept
    {
        for(auto const& p:ros_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto ros_default=find_ros_profile("common@2.0.0")->id;
    inline constexpr std::uint32_t ros_version_of(std::uint32_t id) noexcept { for(auto const& p:ros_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view ros1_child="uwvm_ros_v2.platform_extension.ros1.v1";
    struct ros1_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr ros1_profile ros1_profiles[]{
        {"noetic@1.15.0",0xa62d41d6u,0x010f00u,1u},
    };
    inline constexpr ros1_profile const* find_ros1_profile(std::string_view name) noexcept
    {
        for(auto const& p:ros1_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto ros1_default=find_ros1_profile("noetic@1.15.0")->id;
    inline constexpr std::uint32_t ros1_version_of(std::uint32_t id) noexcept { for(auto const& p:ros1_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view ros2_child="uwvm_ros_v2.platform_extension.ros2.v1";
    struct ros2_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr ros2_profile ros2_profiles[]{
        {"humble@2.0.0",0xbc0c38b8u,0x020000u,2u},
        {"jazzy@2.0.0",0x55990969u,0x020000u,2u},
    };
    inline constexpr ros2_profile const* find_ros2_profile(std::string_view name) noexcept
    {
        for(auto const& p:ros2_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto ros2_default=find_ros2_profile("jazzy@2.0.0")->id;
    inline constexpr std::uint32_t ros2_version_of(std::uint32_t id) noexcept { for(auto const& p:ros2_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view trossen_child="uwvm_ros_v2.platform_extension.trossen.v1";
    struct trossen_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr trossen_profile trossen_profiles[]{
        {"interbotix-ros2@2.0.0",0xd388b6a6u,0x020000u,2u},
        {"interbotix@1.0.0",0x95cb2ed8u,0x010000u,1u},
    };
    inline constexpr trossen_profile const* find_trossen_profile(std::string_view name) noexcept
    {
        for(auto const& p:trossen_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto trossen_default=find_trossen_profile("interbotix@1.0.0")->id;
    inline constexpr std::uint32_t trossen_version_of(std::uint32_t id) noexcept { for(auto const& p:trossen_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view ubtech_child="uwvm_ros_v2.platform_extension.ubtech.v1";
    struct ubtech_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr ubtech_profile ubtech_profiles[]{
        {"tk_sdk@1.0.0",0xff95d500u,0x010000u,2u},
    };
    inline constexpr ubtech_profile const* find_ubtech_profile(std::string_view name) noexcept
    {
        for(auto const& p:ubtech_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto ubtech_default=find_ubtech_profile("tk_sdk@1.0.0")->id;
    inline constexpr std::uint32_t ubtech_version_of(std::uint32_t id) noexcept { for(auto const& p:ubtech_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view ufactory_child="uwvm_ros_v2.platform_extension.ufactory.v1";
    struct ufactory_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr ufactory_profile ufactory_profiles[]{
        {"xarm_ros2@2.0.0",0xae505510u,0x020000u,2u},
        {"xarm_ros@1.0.0",0x2c2043c3u,0x010000u,1u},
    };
    inline constexpr ufactory_profile const* find_ufactory_profile(std::string_view name) noexcept
    {
        for(auto const& p:ufactory_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto ufactory_default=find_ufactory_profile("xarm_ros@1.0.0")->id;
    inline constexpr std::uint32_t ufactory_version_of(std::uint32_t id) noexcept { for(auto const& p:ufactory_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view unitree_child="uwvm_ros_v2.platform_extension.unitree.v1";
    struct unitree_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr unitree_profile unitree_profiles[]{
        {"unitree_ros2@2.0.0",0xbb8994c6u,0x020000u,2u},
    };
    inline constexpr unitree_profile const* find_unitree_profile(std::string_view name) noexcept
    {
        for(auto const& p:unitree_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto unitree_default=find_unitree_profile("unitree_ros2@2.0.0")->id;
    inline constexpr std::uint32_t unitree_version_of(std::uint32_t id) noexcept { for(auto const& p:unitree_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view universal_robots_child="uwvm_ros_v2.platform_extension.universal_robots.v1";
    struct universal_robots_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr universal_robots_profile universal_robots_profiles[]{
        {"ur_ros2@7.3.0",0xd0ae80adu,0x070300u,2u},
    };
    inline constexpr universal_robots_profile const* find_universal_robots_profile(std::string_view name) noexcept
    {
        for(auto const& p:universal_robots_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto universal_robots_default=find_universal_robots_profile("ur_ros2@7.3.0")->id;
    inline constexpr std::uint32_t universal_robots_version_of(std::uint32_t id) noexcept { for(auto const& p:universal_robots_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view wasi_child="uwvm_ros_v2.platform_extension.wasi.v1";
    struct wasi_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr wasi_profile wasi_profiles[]{
        {"wasip1@0.1.0",0x079e2e4du,0x000100u,0u},
    };
    inline constexpr wasi_profile const* find_wasi_profile(std::string_view name) noexcept
    {
        for(auto const& p:wasi_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto wasi_default=find_wasi_profile("wasip1@0.1.0")->id;
    inline constexpr std::uint32_t wasi_version_of(std::uint32_t id) noexcept { for(auto const& p:wasi_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    inline constexpr std::string_view yaskawa_child="uwvm_ros_v2.platform_extension.yaskawa.v1";
    struct yaskawa_profile {std::string_view name; std::uint32_t id,version; unsigned ros;};
    inline constexpr yaskawa_profile yaskawa_profiles[]{
        {"motoros2@0.2.0",0xa2f4d764u,0x000200u,2u},
    };
    inline constexpr yaskawa_profile const* find_yaskawa_profile(std::string_view name) noexcept
    {
        for(auto const& p:yaskawa_profiles) if(p.name==name)return &p;
        return nullptr;
    }
    inline constexpr auto yaskawa_default=find_yaskawa_profile("motoros2@0.2.0")->id;
    inline constexpr std::uint32_t yaskawa_version_of(std::uint32_t id) noexcept { for(auto const& p:yaskawa_profiles) if(p.id==id) return p.version; return UINT32_MAX; }
    struct remaining_descriptor {
        platform_id id;
        std::string_view child;
        std::uint32_t default_profile;
        bool (*find_profile)(std::string_view, std::uint32_t&) noexcept;
        std::uint32_t (*version_of)(std::uint32_t) noexcept;
    };
    inline bool find_abb_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_abb_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_leju_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_leju_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_limx_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_limx_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_nvidia_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_nvidia_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_nvidia_groot_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_nvidia_groot_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_nvidia_isaac_ros_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_nvidia_isaac_ros_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_nvidia_isaac_sim_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_nvidia_isaac_sim_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_pal_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_pal_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_realman_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_realman_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_robotis_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_robotis_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_ros_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_ros_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_ros1_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_ros1_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_ros2_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_ros2_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_trossen_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_trossen_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_ubtech_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_ubtech_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_ufactory_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_ufactory_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_unitree_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_unitree_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_universal_robots_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_universal_robots_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_wasi_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_wasi_profile(name)) { out=p->id; return true; } return false; }
    inline bool find_yaskawa_profile_id(std::string_view name, std::uint32_t& out) noexcept { if(auto const* p=find_yaskawa_profile(name)) { out=p->id; return true; } return false; }
    inline constexpr std::array<remaining_descriptor, 20> remaining_descriptors{{
        {platform_id::abb, abb_child, abb_default, &find_abb_profile_id, &abb_version_of},
        {platform_id::leju, leju_child, leju_default, &find_leju_profile_id, &leju_version_of},
        {platform_id::limx, limx_child, limx_default, &find_limx_profile_id, &limx_version_of},
        {platform_id::nvidia, nvidia_child, nvidia_default, &find_nvidia_profile_id, &nvidia_version_of},
        {platform_id::nvidia_groot, nvidia_groot_child, nvidia_groot_default, &find_nvidia_groot_profile_id, &nvidia_groot_version_of},
        {platform_id::nvidia_isaac_ros, nvidia_isaac_ros_child, nvidia_isaac_ros_default, &find_nvidia_isaac_ros_profile_id, &nvidia_isaac_ros_version_of},
        {platform_id::nvidia_isaac_sim, nvidia_isaac_sim_child, nvidia_isaac_sim_default, &find_nvidia_isaac_sim_profile_id, &nvidia_isaac_sim_version_of},
        {platform_id::pal, pal_child, pal_default, &find_pal_profile_id, &pal_version_of},
        {platform_id::realman, realman_child, realman_default, &find_realman_profile_id, &realman_version_of},
        {platform_id::robotis, robotis_child, robotis_default, &find_robotis_profile_id, &robotis_version_of},
        {platform_id::ros, ros_child, ros_default, &find_ros_profile_id, &ros_version_of},
        {platform_id::ros1, ros1_child, ros1_default, &find_ros1_profile_id, &ros1_version_of},
        {platform_id::ros2, ros2_child, ros2_default, &find_ros2_profile_id, &ros2_version_of},
        {platform_id::trossen, trossen_child, trossen_default, &find_trossen_profile_id, &trossen_version_of},
        {platform_id::ubtech, ubtech_child, ubtech_default, &find_ubtech_profile_id, &ubtech_version_of},
        {platform_id::ufactory, ufactory_child, ufactory_default, &find_ufactory_profile_id, &ufactory_version_of},
        {platform_id::unitree, unitree_child, unitree_default, &find_unitree_profile_id, &unitree_version_of},
        {platform_id::universal_robots, universal_robots_child, universal_robots_default, &find_universal_robots_profile_id, &universal_robots_version_of},
        {platform_id::wasi, wasi_child, wasi_default, &find_wasi_profile_id, &wasi_version_of},
        {platform_id::yaskawa, yaskawa_child, yaskawa_default, &find_yaskawa_profile_id, &yaskawa_version_of},
    }};
