cmake_minimum_required(VERSION 3.8)
project(task_orchestrator)

if(CMAKE_COMPILER_IS_GNUCXX OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()

find_package(ament_cmake REQUIRED)
find_package(ament_index_cpp REQUIRED)
find_package(behaviortree_cpp REQUIRED)
find_package(diagnostic_msgs REQUIRED)
find_package(rclcpp REQUIRED)
find_package(rclcpp_action REQUIRED)
find_package(robot_task_interfaces REQUIRED)
find_package(runtime_capabilities REQUIRED)
find_package(runtime_history REQUIRED)
find_package(std_msgs REQUIRED)

add_library(ready_state src/ready_state.cpp)
target_compile_features(ready_state PUBLIC cxx_std_17)
target_include_directories(ready_state PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)

add_executable(task_orchestrator_node src/task_orchestrator_node.cpp)
target_compile_features(task_orchestrator_node PUBLIC cxx_std_17)
target_link_libraries(task_orchestrator_node ready_state runtime_history::runtime_history_store
  runtime_capabilities::runtime_capabilities_manifest
  robot_task_interfaces::robot_task_interfaces_error_code)
ament_target_dependencies(task_orchestrator_node
  ament_index_cpp
  behaviortree_cpp
  diagnostic_msgs
  rclcpp
  rclcpp_action
  robot_task_interfaces
  std_msgs)

install(TARGETS ready_state task_orchestrator_node
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION lib/${PROJECT_NAME})
install(DIRECTORY include/ DESTINATION include)
install(DIRECTORY config/ DESTINATION share/${PROJECT_NAME}/config)

if(BUILD_TESTING)
  find_package(ament_cmake_gtest REQUIRED)
  find_package(launch_testing_ament_cmake REQUIRED)
  find_package(ament_lint_auto REQUIRED)
  # The project has no license headers yet.
  set(ament_cmake_copyright_FOUND TRUE)
  set(ament_cmake_cpplint_FOUND TRUE)
  ament_lint_auto_find_test_dependencies()
  ament_add_gtest(test_ready_state test/test_ready_state.cpp)
  target_link_libraries(test_ready_state ready_state)

  add_library(task_orchestrator_node_test_lib src/task_orchestrator_node.cpp)
  target_compile_definitions(task_orchestrator_node_test_lib PRIVATE TASK_ORCHESTRATOR_NO_MAIN)
  target_compile_features(task_orchestrator_node_test_lib PUBLIC cxx_std_17)
  target_include_directories(task_orchestrator_node_test_lib PRIVATE src)
  target_link_libraries(task_orchestrator_node_test_lib ready_state
    runtime_history::runtime_history_store runtime_capabilities::runtime_capabilities_manifest
    robot_task_interfaces::robot_task_interfaces_error_code)
  ament_target_dependencies(task_orchestrator_node_test_lib
    ament_index_cpp behaviortree_cpp diagnostic_msgs rclcpp rclcpp_action
    robot_task_interfaces std_msgs)

  # A recorded task_id, an empty task_id, and the no-database case at the
  # workflow entry point. Uses a real SQLite file, not a stub.
  ament_add_gtest(test_entry_validation test/test_entry_validation.cpp)
  target_include_directories(test_entry_validation PRIVATE src)
  target_link_libraries(test_entry_validation task_orchestrator_node_test_lib)
  ament_target_dependencies(test_entry_validation
    rclcpp rclcpp_action robot_task_interfaces std_msgs)
  set_tests_properties(test_entry_validation PROPERTIES
    ENVIRONMENT "ROS_DOMAIN_ID=183;ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST")

  ament_add_gtest(test_orchestrator_faults test/test_orchestrator_faults.cpp)
  target_include_directories(test_orchestrator_faults PRIVATE src)
  target_link_libraries(test_orchestrator_faults task_orchestrator_node_test_lib)
  ament_target_dependencies(test_orchestrator_faults
    rclcpp rclcpp_action robot_task_interfaces std_msgs)

  # ListCapabilities over ROS: the shipped manifest is the fixture, so the
  # service and the loader cannot silently disagree.
  ament_add_gtest(test_list_capabilities test/test_list_capabilities.cpp)
  target_include_directories(test_list_capabilities PRIVATE src)
  target_link_libraries(test_list_capabilities task_orchestrator_node_test_lib)
  target_compile_definitions(test_list_capabilities PRIVATE
    CAPABILITIES_CONFIG="${CMAKE_CURRENT_SOURCE_DIR}/../runtime_capabilities/config/capabilities.yaml")
  ament_target_dependencies(test_list_capabilities rclcpp robot_task_interfaces)
  set_tests_properties(test_list_capabilities PROPERTIES
    ENVIRONMENT "ROS_DOMAIN_ID=184;ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST")

  add_launch_test(test/test_workflow_launch.py TIMEOUT 30)
  add_launch_test(test/test_worker_exception_launch.py TIMEOUT 20)
  set_tests_properties(
    test_test_workflow_launch.py
    test_test_worker_exception_launch.py
    PROPERTIES RUN_SERIAL TRUE)
  set_tests_properties(test_test_workflow_launch.py PROPERTIES
    ENVIRONMENT "ROS_DOMAIN_ID=181;ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST")
  set_tests_properties(test_test_worker_exception_launch.py PROPERTIES
    ENVIRONMENT "ROS_DOMAIN_ID=182;ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST")
endif()

ament_package()
