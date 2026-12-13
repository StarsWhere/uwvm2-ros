/** @file
 * @brief Closed portable validators shared by scene configuration and ROS workers.
 * @details These validate complete canonical messages without ROS headers, native
 * pointers, dynamic type loading or allocation. Native codec classes inherit the
 * same validate function, so exact trusted validator identity remains meaningful.
 * Unknown schemas are refused; this fixed registry does not claim generic IDL.
 */
#pragma once
#include "wire.h"
#include <cmath>
#include <array>
namespace uwvm2::imported::ros::scene::communication::codecs
{
    inline bool text(wire::reader& in,std::string_view& out) noexcept
    {return in.text(out)&&out.find('\0')==out.npos;}
    inline bool stamp(wire::reader& in) noexcept
    {std::int64_t seconds{};std::uint64_t nanos{};return in.i64(seconds)&&seconds>=INT32_MIN&&seconds<=INT32_MAX&&in.u64(nanos)&&nanos<1000000000;}
    struct string
    {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};std::string_view value;return text(in,value)&&in.done();}};
    struct boolean
    {static bool validate(wire::bytes bytes) noexcept{return bytes.size()==1&&bytes[0]<=1;}};
    struct set_bool_request:boolean{};
    struct set_bool_response
    {static bool validate(wire::bytes bytes) noexcept{return !bytes.empty()&&bytes[0]<=1&&string::validate(bytes.subspan(1));}};
    struct lookup_goal
    {
        static bool validate(wire::bytes bytes) noexcept
        {wire::reader in{bytes};std::string_view a,b,c;bool advanced{};return text(in,a)&&text(in,b)&&stamp(in)&&stamp(in)&&stamp(in)&&text(in,c)&&in.boolean(advanced)&&in.done();}
    };
    struct lookup_feedback
    {static bool validate(wire::bytes bytes) noexcept{return bytes.empty();}};
    struct lookup_result
    {
        static bool validate(wire::bytes bytes) noexcept
        {
            wire::reader in{bytes};std::string_view frame,child,message;if(!stamp(in)||!text(in,frame)||!text(in,child))return false;
            for(unsigned i{};i<7;++i){double value{};if(!in.f64(value)||!std::isfinite(value))return false;}
            std::uint64_t error{};return in.u64(error)&&error<=UINT8_MAX&&text(in,message)&&in.done();
        }
    };
    inline bool finite_f64_n(wire::reader& in,unsigned count) noexcept
    {return in.f64_finite_n(count);}
    inline bool any_f64_n(wire::reader& in,unsigned count) noexcept
    {return in.skip_u64_n(count);}
    struct empty_record {static bool validate(wire::bytes bytes) noexcept{return bytes.empty();}};
    struct scalar_i32 {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};std::int64_t v{};return in.i64(v)&&v>=INT32_MIN&&v<=INT32_MAX&&in.done();}};
    struct scalar_i64 {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};std::int64_t v{};return in.i64(v)&&in.done();}};
    struct scalar_u32 {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};std::uint64_t v{};return in.u64(v)&&v<=UINT32_MAX&&in.done();}};
    struct scalar_u64 {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};std::uint64_t v{};return in.u64(v)&&in.done();}};
    struct scalar_f64 {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};double v{};return in.f64(v)&&std::isfinite(v)&&in.done();}};
    struct builtin_time {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};return stamp(in)&&in.done();}};
    struct builtin_duration {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};std::int64_t s{},ns{};return in.i64(s)&&s>=INT32_MIN&&s<=INT32_MAX&&in.i64(ns)&&ns>-1000000000&&ns<1000000000&&in.done();}};
    struct std_header {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};std::string_view frame;return stamp(in)&&text(in,frame)&&in.done();}};
    struct vector3 {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};return finite_f64_n(in,3)&&in.done();}};
    struct quaternion_msg {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};return finite_f64_n(in,4)&&in.done();}};
    struct pose_msg {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};return finite_f64_n(in,7)&&in.done();}};
    struct pose_stamped {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};std::string_view frame;return stamp(in)&&text(in,frame)&&finite_f64_n(in,7)&&in.done();}};
    struct twist_msg {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};return finite_f64_n(in,6)&&in.done();}};
    struct twist_stamped {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};std::string_view frame;return stamp(in)&&text(in,frame)&&finite_f64_n(in,6)&&in.done();}};
    struct transform_stamped {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};std::string_view frame,child;return stamp(in)&&text(in,frame)&&text(in,child)&&finite_f64_n(in,7)&&in.done();}};
    struct sensor_imu
    {
        static bool validate(wire::bytes bytes) noexcept
        {wire::reader in{bytes};std::string_view frame;return stamp(in)&&text(in,frame)&&finite_f64_n(in,4)&&any_f64_n(in,9)&&finite_f64_n(in,3)&&any_f64_n(in,9)&&finite_f64_n(in,3)&&any_f64_n(in,9)&&in.done();}
    };
    struct sensor_joint_state
    {
        static bool validate(wire::bytes bytes) noexcept
        {
            wire::reader in{bytes};std::string_view frame;std::uint64_t names{},pos{},vel{},eff{};
            if(!stamp(in)||!text(in,frame)||!in.u64(names)||names>256)return false;
            for(std::uint64_t i{};i<names;++i){std::string_view item;if(!text(in,item)||item.empty()||item.size()>128)return false;}
            for(auto* count:{&pos,&vel,&eff})
            {if(!in.u64(*count)||*count>256||(*count&&*count!=names))return false;if(!finite_f64_n(in,static_cast<unsigned>(*count)))return false;}
            return in.done();
        }
    };
    struct sensor_laser_scan
    {
        static bool validate(wire::bytes bytes) noexcept
        {
            wire::reader in{bytes};std::string_view frame;std::uint64_t ranges{},intensities{};
            if(!stamp(in)||!text(in,frame)||!finite_f64_n(in,7)||!in.u64(ranges)||ranges>8192||!any_f64_n(in,static_cast<unsigned>(ranges)))return false;
            if(!in.u64(intensities)||intensities>8192||(intensities&&intensities!=ranges)||!any_f64_n(in,static_cast<unsigned>(intensities)))return false;
            return in.done();
        }
    };
    struct sensor_battery_state
    {
        static bool validate(wire::bytes bytes) noexcept
        {
            wire::reader in{bytes};std::string_view frame,loc,serial;std::uint64_t status{},health{},tech{};bool present{};
            return stamp(in)&&text(in,frame)&&finite_f64_n(in,7)&&in.u64(status)&&status<=4&&in.u64(health)&&health<=8&&in.u64(tech)&&tech<=6&&in.boolean(present)&&text(in,loc)&&text(in,serial)&&in.done();
        }
    };
    struct nav_odometry
    {
        static bool validate(wire::bytes bytes) noexcept
        {wire::reader in{bytes};std::string_view frame,child;return stamp(in)&&text(in,frame)&&text(in,child)&&finite_f64_n(in,7)&&any_f64_n(in,36)&&finite_f64_n(in,6)&&any_f64_n(in,36)&&in.done();}
    };
    struct tf2_message
    {
        static bool validate(wire::bytes bytes) noexcept
        {
            wire::reader in{bytes};std::uint64_t count{};if(!in.u64(count)||count>128)return false;
            for(std::uint64_t i{};i<count;++i){std::string_view frame,child;if(!stamp(in)||!text(in,frame)||!text(in,child)||!finite_f64_n(in,7))return false;}
            return in.done();
        }
    };
    struct diagnostic_status_msg
    {
        static bool validate(wire::bytes bytes) noexcept
        {
            wire::reader in{bytes};std::uint64_t level{},pairs{};std::string_view name,msg,hw;
            if(!in.u64(level)||level>3||!text(in,name)||!text(in,msg)||!text(in,hw)||!in.u64(pairs)||pairs>128)return false;
            for(std::uint64_t i{};i<pairs;++i){std::string_view k,v;if(!text(in,k)||!text(in,v))return false;}
            return in.done();
        }
    };
    struct add_two_ints_request
    {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};std::int64_t a{},b{};return in.i64(a)&&in.i64(b)&&in.done();}};
    struct add_two_ints_response:scalar_i64{};
    struct i64_sequence
    {
        static bool validate(wire::bytes bytes) noexcept
        {
            wire::reader in{bytes};std::uint64_t n{};if(!in.u64(n)||n>1024)return false;
            return in.skip_u64_n(n)&&in.done();
        }
    };
    struct fibonacci_goal:scalar_i32{};
    struct fibonacci_feedback:i64_sequence{};
    struct fibonacci_result:i64_sequence{};
    struct trajectory_goal
    {
        static bool validate(wire::bytes bytes) noexcept
        {
            wire::reader in{bytes};std::string_view frame;std::uint64_t joints{},points{};
            if(!stamp(in)||!text(in,frame)||!in.u64(joints)||!joints||joints>64)return false;
            for(std::uint64_t i{};i<joints;++i){std::string_view j;if(!text(in,j)||j.empty())return false;}
            if(!in.u64(points)||!points||points>512)return false;
            for(std::uint64_t p{};p<points;++p){std::int64_t s{},ns{};if(!finite_f64_n(in,static_cast<unsigned>(joints))||!in.i64(s)||s<0||!in.i64(ns)||ns<0||ns>=1000000000)return false;}
            return in.done();
        }
    };
    struct trajectory_feedback
    {
        static bool validate(wire::bytes bytes) noexcept
        {
            wire::reader in{bytes};std::string_view frame;std::uint64_t joints{};
            if(!stamp(in)||!text(in,frame)||!in.u64(joints)||!joints||joints>64)return false;
            for(std::uint64_t i{};i<joints;++i){std::string_view j;if(!text(in,j)||j.empty())return false;}
            return finite_f64_n(in,static_cast<unsigned>(joints*3))&&in.done();
        }
    };
    struct trajectory_result
    {static bool validate(wire::bytes bytes) noexcept{wire::reader in{bytes};std::int64_t code{};std::string_view detail;return in.i64(code)&&code>=-5&&code<=0&&text(in,detail)&&in.done();}};
    struct descriptor
    {std::string_view codec,identity,encoding,schema;bool(*validate)(wire::bytes) noexcept;};
    inline constexpr std::array descriptors{
        descriptor{"std-string","std_msgs/msg/String","scene-canonical","text<utf8,no-nul>",string::validate},
        descriptor{"std-bool","std_msgs/msg/Bool","scene-canonical","u8<bool>",boolean::validate},
        descriptor{"std-empty","std_msgs/msg/Empty","scene-canonical","empty",empty_record::validate},
        descriptor{"std-int32","std_msgs/msg/Int32","scene-canonical","i64<i32>",scalar_i32::validate},
        descriptor{"std-int64","std_msgs/msg/Int64","scene-canonical","i64",scalar_i64::validate},
        descriptor{"std-uint32","std_msgs/msg/UInt32","scene-canonical","u64<u32>",scalar_u32::validate},
        descriptor{"std-uint64","std_msgs/msg/UInt64","scene-canonical","u64",scalar_u64::validate},
        descriptor{"std-float64","std_msgs/msg/Float64","scene-canonical","f64<finite>",scalar_f64::validate},
        descriptor{"std-header","std_msgs/msg/Header","scene-canonical","stamp:(i64<i32>,u64<ns>),frame:text",std_header::validate},
        descriptor{"builtin-time","builtin_interfaces/msg/Time","scene-canonical","stamp:(i64<i32>,u64<ns>)",builtin_time::validate},
        descriptor{"builtin-duration","builtin_interfaces/msg/Duration","scene-canonical","duration:(i64<i32>,i64<ns>)",builtin_duration::validate},
        descriptor{"rosgraph-clock","rosgraph_msgs/msg/Clock","scene-canonical","clock:(i64<i32>,u64<ns>)",builtin_time::validate},
        descriptor{"geometry-vector3","geometry_msgs/msg/Vector3","scene-canonical","3*f64<finite>",vector3::validate},
        descriptor{"geometry-point","geometry_msgs/msg/Point","scene-canonical","3*f64<finite>",vector3::validate},
        descriptor{"geometry-quaternion","geometry_msgs/msg/Quaternion","scene-canonical","4*f64<finite>",quaternion_msg::validate},
        descriptor{"geometry-pose","geometry_msgs/msg/Pose","scene-canonical","7*f64<finite>",pose_msg::validate},
        descriptor{"geometry-pose-stamped","geometry_msgs/msg/PoseStamped","scene-canonical","header,7*f64<finite>",pose_stamped::validate},
        descriptor{"geometry-twist","geometry_msgs/msg/Twist","scene-canonical","6*f64<finite>",twist_msg::validate},
        descriptor{"geometry-twist-stamped","geometry_msgs/msg/TwistStamped","scene-canonical","header,6*f64<finite>",twist_stamped::validate},
        descriptor{"geometry-transform-stamped","geometry_msgs/msg/TransformStamped","scene-canonical","header,child:text,7*f64<finite>",transform_stamped::validate},
        descriptor{"geometry-wrench-stamped","geometry_msgs/msg/WrenchStamped","scene-canonical","header,6*f64<finite>",twist_stamped::validate},
        descriptor{"sensor-imu","sensor_msgs/msg/Imu","scene-canonical","header,q:4*f64,cov:9*f64,w:3*f64,cov:9*f64,a:3*f64,cov:9*f64",sensor_imu::validate},
        descriptor{"sensor-joint-state","sensor_msgs/msg/JointState","scene-canonical","header,name:seq<=256<text>,pos/vel/eff:seq<=256<f64>",sensor_joint_state::validate},
        descriptor{"sensor-laser-scan","sensor_msgs/msg/LaserScan","scene-canonical","header,7*f64<finite>,ranges/intensities:seq<=8192<f64>",sensor_laser_scan::validate},
        descriptor{"sensor-battery-state","sensor_msgs/msg/BatteryState","scene-canonical","header,7*f64<finite>,status/health/tech:u64,present:bool,loc/serial:text",sensor_battery_state::validate},
        descriptor{"nav-odometry","nav_msgs/msg/Odometry","scene-canonical","header,child:text,pose:43*f64,twist:42*f64",nav_odometry::validate},
        descriptor{"tf2-message","tf2_msgs/msg/TFMessage","scene-canonical","transforms:seq<=128<TransformStamped>",tf2_message::validate},
        descriptor{"diagnostic-status","diagnostic_msgs/msg/DiagnosticStatus","scene-canonical","level:u64<=3,name/msg/hw:text,values:seq<=128<(text,text)>",diagnostic_status_msg::validate},
        descriptor{"set-bool-request","std_srvs/srv/SetBool_Request","scene-canonical","u8<bool>",set_bool_request::validate},
        descriptor{"set-bool-response","std_srvs/srv/SetBool_Response","scene-canonical","u8<bool>,text<utf8,no-nul>",set_bool_response::validate},
        descriptor{"trigger-request","std_srvs/srv/Trigger_Request","scene-canonical","empty",empty_record::validate},
        descriptor{"trigger-response","std_srvs/srv/Trigger_Response","scene-canonical","u8<bool>,text<utf8,no-nul>",set_bool_response::validate},
        descriptor{"empty-srv-request","std_srvs/srv/Empty_Request","scene-canonical","empty",empty_record::validate},
        descriptor{"empty-srv-response","std_srvs/srv/Empty_Response","scene-canonical","empty",empty_record::validate},
        descriptor{"add-two-ints-request","example_interfaces/srv/AddTwoInts_Request","scene-canonical","2*i64",add_two_ints_request::validate},
        descriptor{"add-two-ints-response","example_interfaces/srv/AddTwoInts_Response","scene-canonical","i64",add_two_ints_response::validate},
        descriptor{"ros1-two-ints-request","roscpp_tutorials/TwoIntsRequest","scene-canonical","2*i64",add_two_ints_request::validate},
        descriptor{"ros1-two-ints-response","roscpp_tutorials/TwoIntsResponse","scene-canonical","i64",add_two_ints_response::validate},
        descriptor{"lookup-transform-goal","tf2_msgs/action/LookupTransform_Goal","scene-canonical","target:text,source:text,source_time:(i64<i32>,u64<ns>),timeout:(i64<i32>,u64<ns>),target_time:(i64<i32>,u64<ns>),fixed:text,advanced:u64<bool>",lookup_goal::validate},
        descriptor{"lookup-transform-feedback","tf2_msgs/action/LookupTransform_Feedback","scene-canonical","empty",lookup_feedback::validate},
        descriptor{"lookup-transform-result","tf2_msgs/action/LookupTransform_Result","scene-canonical","stamp:(i64<i32>,u64<ns>),frame:text,child:text,translation:3*f64<finite>,rotation:4*f64<finite>,error:u64<u8>,message:text",lookup_result::validate},
        descriptor{"fibonacci-goal","action_tutorials_interfaces/action/Fibonacci_Goal","scene-canonical","order:i64<i32>",fibonacci_goal::validate},
        descriptor{"fibonacci-feedback","action_tutorials_interfaces/action/Fibonacci_Feedback","scene-canonical","partial_sequence:seq<=1024<i64>",fibonacci_feedback::validate},
        descriptor{"fibonacci-result","action_tutorials_interfaces/action/Fibonacci_Result","scene-canonical","sequence:seq<=1024<i64>",fibonacci_result::validate},
        descriptor{"ros1-fibonacci-goal","actionlib_tutorials/FibonacciGoal","scene-canonical","order:i64<i32>",fibonacci_goal::validate},
        descriptor{"ros1-fibonacci-feedback","actionlib_tutorials/FibonacciFeedback","scene-canonical","sequence:seq<=1024<i64>",fibonacci_feedback::validate},
        descriptor{"ros1-fibonacci-result","actionlib_tutorials/FibonacciResult","scene-canonical","sequence:seq<=1024<i64>",fibonacci_result::validate},
        descriptor{"follow-joint-trajectory-goal","control_msgs/action/FollowJointTrajectory_Goal","scene-canonical","header,joints:seq<=64<text>,points:seq<=512<(positions,time_from_start)>",trajectory_goal::validate},
        descriptor{"follow-joint-trajectory-feedback","control_msgs/action/FollowJointTrajectory_Feedback","scene-canonical","header,joints:seq<=64<text>,desired/actual/error:3*N*f64",trajectory_feedback::validate},
        descriptor{"follow-joint-trajectory-result","control_msgs/action/FollowJointTrajectory_Result","scene-canonical","error_code:i64[-5..0],error_string:text",trajectory_result::validate}};
    struct service_descriptor
    {std::string_view service_type,request_codec,response_codec;};
    inline constexpr std::array service_descriptors{
        service_descriptor{"std_srvs/srv/SetBool","set-bool-request","set-bool-response"},
        service_descriptor{"std_srvs/srv/Trigger","trigger-request","trigger-response"},
        service_descriptor{"std_srvs/srv/Empty","empty-srv-request","empty-srv-response"},
        service_descriptor{"example_interfaces/srv/AddTwoInts","add-two-ints-request","add-two-ints-response"},
        service_descriptor{"roscpp_tutorials/TwoInts","ros1-two-ints-request","ros1-two-ints-response"}};
    struct action_descriptor
    {std::string_view action_type,goal_codec,feedback_codec,result_codec;bool(*goal)(wire::bytes) noexcept;bool(*feedback)(wire::bytes) noexcept;bool(*result)(wire::bytes) noexcept;};
    inline constexpr std::array action_descriptors{
        action_descriptor{"tf2_msgs/action/LookupTransform","lookup-transform-goal","lookup-transform-feedback","lookup-transform-result",lookup_goal::validate,lookup_feedback::validate,lookup_result::validate},
        action_descriptor{"action_tutorials_interfaces/action/Fibonacci","fibonacci-goal","fibonacci-feedback","fibonacci-result",fibonacci_goal::validate,fibonacci_feedback::validate,fibonacci_result::validate},
        action_descriptor{"actionlib_tutorials/Fibonacci","ros1-fibonacci-goal","ros1-fibonacci-feedback","ros1-fibonacci-result",fibonacci_goal::validate,fibonacci_feedback::validate,fibonacci_result::validate},
        action_descriptor{"control_msgs/action/FollowJointTrajectory","follow-joint-trajectory-goal","follow-joint-trajectory-feedback","follow-joint-trajectory-result",trajectory_goal::validate,trajectory_feedback::validate,trajectory_result::validate}};
    inline descriptor const* find(std::string_view name) noexcept
    {
        auto check=[&](std::initializer_list<std::size_t> idxs) noexcept -> descriptor const* {
            for(auto i:idxs)if(descriptors[i].codec==name)return &descriptors[i];
            return nullptr;
        };
        switch(name.size())
        {
        case 8: return check({1});
        case 9: return check({2,3,4});
        case 10: return check({0,5,6,8,21});
        case 11: return check({7,26});
        case 12: return check({9,25});
        case 13: return check({15});
        case 14: return check({11,13,17,41});
        case 15: return check({30});
        case 16: return check({10,12,28,31,43});
        case 17: return check({23,27,29,32});
        case 18: return check({22,33,42});
        case 19: return check({14,44});
        case 20: return check({24,34});
        case 21: return check({16,35,36,38,46});
        case 22: return check({18,37});
        case 23: return check({20,40,45});
        case 25: return check({39});
        case 26: return check({19});
        case 28: return check({47});
        case 30: return check({49});
        case 32: return check({48});
        default: return nullptr;
        }
    }
    inline service_descriptor const* find_service(std::string_view name) noexcept
    {for(auto const& value:service_descriptors)if(value.service_type==name)return &value;return nullptr;}
    inline action_descriptor const* find_action(std::string_view name) noexcept
    {for(auto const& value:action_descriptors)if(value.action_type==name)return &value;return nullptr;}
    inline bool canonical_type_path(std::string_view text,std::string_view middle) noexcept
    {
        if(text.empty()||text.size()>255)return false;
        auto first=text.find('/');if(first==text.npos||!first)return false;
        auto pkg=text.substr(0,first),rest=text.substr(first+1);
        for(unsigned char c:pkg)if(!((c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'))return false;
        if(pkg.front()<'a'||pkg.front()>'z')return false;
        if(!middle.empty()&&rest.starts_with(middle)&&rest.size()>middle.size()+1&&rest[middle.size()]=='/')rest.remove_prefix(middle.size()+1);
        else if(rest.find('/')!=rest.npos)return false;
        if(rest.empty()||!((rest.front()>='A'&&rest.front()<='Z')||(rest.front()>='a'&&rest.front()<='z')))return false;
        for(unsigned char c:rest)if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'))return false;
        return true;
    }
}
