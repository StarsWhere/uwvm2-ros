cmake_minimum_required(VERSION 3.22)
project(scenario_sros_worker LANGUAGES CXX)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(ament_cmake REQUIRED)
find_package(rclcpp REQUIRED)
find_package(rmw REQUIRED)
find_package(std_msgs REQUIRED)
find_package(std_srvs REQUIRED)
find_package(geometry_msgs REQUIRED)
find_package(fastrtps REQUIRED)
find_package(fastcdr REQUIRED)

get_filename_component(UWVM_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(REGISTRY "${CMAKE_CURRENT_BINARY_DIR}/scenario_bounded_topics.h")
add_custom_command(OUTPUT "${REGISTRY}"
  COMMAND "${CMAKE_COMMAND}" -E rm -f "${REGISTRY}" "${REGISTRY}.json"
  COMMAND "${Python3_EXECUTABLE}" "${UWVM_ROOT}/tools/ros_scene/make_bounded_topic_registry.py"
    --type-description /opt/ros/jazzy/share/std_msgs/msg/UInt64.json
    --type-description /opt/ros/jazzy/share/geometry_msgs/msg/Point.json
    --type-description /opt/ros/jazzy/share/geometry_msgs/msg/Twist.json
    --comparison-work 4096 --output "${REGISTRY}"
  DEPENDS "${UWVM_ROOT}/tools/ros_scene/make_bounded_topic_registry.py"
    "${UWVM_ROOT}/tools/ros_scene/make_bounded_ros2_schema.py"
    "${UWVM_ROOT}/tools/ros_scene/bounded_message_definition.py"
    /opt/ros/jazzy/share/std_msgs/msg/UInt64.json
    /opt/ros/jazzy/share/geometry_msgs/msg/Point.json
    /opt/ros/jazzy/share/geometry_msgs/msg/Twist.json
  VERBATIM)
add_executable(scenario-sros-worker
  "${UWVM_ROOT}/tools/ros_scene/scenario_sros_worker.cpp"
  "${UWVM_ROOT}/tools/ros_scene/communication_worker_native_backend.cpp"
  "${REGISTRY}")
target_compile_features(scenario-sros-worker PRIVATE cxx_std_23)
target_compile_definitions(scenario-sros-worker PRIVATE UWVM_SCENARIO_SROS_WORKER
  "UWVM_ROS_BOUNDED_TOPICS_HEADER=\"${REGISTRY}\"")
target_include_directories(scenario-sros-worker PRIVATE "${UWVM_ROOT}/src")
target_include_directories(scenario-sros-worker SYSTEM PRIVATE "${UWVM_ROOT}/third-parties/fast_io/include")
ament_target_dependencies(scenario-sros-worker rclcpp rmw std_msgs std_srvs geometry_msgs)
target_link_libraries(scenario-sros-worker fastrtps fastcdr dl pthread)
set_target_properties(scenario-sros-worker PROPERTIES BUILD_RPATH "/opt/ros/jazzy/lib" INSTALL_RPATH "/opt/ros/jazzy/lib")
install(TARGETS scenario-sros-worker RUNTIME DESTINATION bin)
