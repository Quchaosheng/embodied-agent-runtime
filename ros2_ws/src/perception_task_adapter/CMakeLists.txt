cmake_minimum_required(VERSION 3.8)
project(perception_task_adapter)

if(CMAKE_COMPILER_IS_GNUCXX OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()

find_package(ament_cmake REQUIRED)
find_package(rclcpp REQUIRED)
find_package(rclcpp_action REQUIRED)
find_package(robot_task_interfaces REQUIRED)
find_package(sensor_msgs REQUIRED)
find_package(OpenCV REQUIRED COMPONENTS core imgproc imgcodecs videoio aruco calib3d)

add_library(marker_pose src/marker_pose.cpp)
target_compile_features(marker_pose PUBLIC cxx_std_17)
target_include_directories(marker_pose PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_include_directories(marker_pose SYSTEM PUBLIC ${OpenCV_INCLUDE_DIRS})
target_link_libraries(marker_pose PUBLIC ${OpenCV_LIBS})

add_library(marker_trigger src/marker_trigger.cpp)
target_compile_features(marker_trigger PUBLIC cxx_std_17)
target_include_directories(marker_trigger PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(marker_trigger PUBLIC marker_pose)

add_library(aruco_detector src/aruco_detector.cpp)
target_compile_features(aruco_detector PUBLIC cxx_std_17)
target_include_directories(aruco_detector PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_include_directories(aruco_detector SYSTEM PUBLIC ${OpenCV_INCLUDE_DIRS})
target_link_libraries(aruco_detector PUBLIC marker_pose ${OpenCV_LIBS})

add_library(image_input src/image_input.cpp)
target_compile_features(image_input PUBLIC cxx_std_17)
target_include_directories(image_input PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_include_directories(image_input SYSTEM PUBLIC ${OpenCV_INCLUDE_DIRS})
ament_target_dependencies(image_input sensor_msgs)
target_link_libraries(image_input ${OpenCV_LIBS})

add_library(perception_task_adapter_node_lib src/perception_task_adapter_node.cpp)
target_compile_features(perception_task_adapter_node_lib PUBLIC cxx_std_17)
target_include_directories(perception_task_adapter_node_lib PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
ament_target_dependencies(perception_task_adapter_node_lib rclcpp rclcpp_action robot_task_interfaces sensor_msgs)
target_link_libraries(perception_task_adapter_node_lib marker_pose marker_trigger aruco_detector image_input)

add_executable(perception_task_adapter_node src/perception_task_adapter_main.cpp)
target_link_libraries(perception_task_adapter_node perception_task_adapter_node_lib)

install(TARGETS marker_pose marker_trigger aruco_detector image_input perception_task_adapter_node_lib
  EXPORT export_perception_task_adapter
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib)
install(TARGETS perception_task_adapter_node
  RUNTIME DESTINATION lib/${PROJECT_NAME})
install(DIRECTORY include/ DESTINATION include)
install(DIRECTORY config/ DESTINATION share/${PROJECT_NAME}/config)

if(BUILD_TESTING)
  find_package(ament_cmake_gtest REQUIRED)
  find_package(ament_lint_auto REQUIRED)
  set(ament_cmake_copyright_FOUND TRUE)
  set(ament_cmake_cpplint_FOUND TRUE)
  ament_lint_auto_find_test_dependencies()

  ament_add_gtest(test_marker_trigger test/test_marker_trigger.cpp)
  target_link_libraries(test_marker_trigger marker_trigger)

  ament_add_gtest(test_marker_pose test/test_marker_pose.cpp)
  target_link_libraries(test_marker_pose aruco_detector marker_pose)
  target_compile_definitions(test_marker_pose PRIVATE
    PERCEPTION_X5_DEMO_IMAGE="${CMAKE_CURRENT_SOURCE_DIR}/../../../docs/assets/x5-aruco-live-demo.jpg")

  ament_add_gtest(test_aruco_detector test/test_aruco_detector.cpp)
  target_link_libraries(test_aruco_detector aruco_detector marker_pose)

  ament_add_gtest(test_image_input test/test_image_input.cpp)
  target_link_libraries(test_image_input image_input marker_pose)
  ament_target_dependencies(test_image_input sensor_msgs)

  ament_add_gtest(test_action_submission test/test_action_submission.cpp)
  target_link_libraries(test_action_submission perception_task_adapter_node_lib)
  ament_target_dependencies(test_action_submission rclcpp rclcpp_action robot_task_interfaces sensor_msgs)
endif()

ament_export_targets(export_perception_task_adapter HAS_LIBRARY_TARGET)
ament_package()
