#pragma once

#include <cstdint>
#include <string>

#include <opencv2/core.hpp>
#include <sensor_msgs/msg/camera_info.hpp>
#include <sensor_msgs/msg/image.hpp>

#include "perception_task_adapter/marker_pose.hpp"

namespace perception_task_adapter
{

// Convert a sensor_msgs/Image into an owning cv::Mat.
//
// Supported encodings are bgr8, rgb8, bgra8, rgba8 and mono8. Anything else is
// rejected instead of being reinterpreted as bytes: misreading an encoding
// would turn a marker image into noise without an error.
// Throws std::invalid_argument for zero-size, truncated, oversize-step or
// unsupported messages.
cv::Mat image_to_mat(const sensor_msgs::msg::Image & message);

// Build the pinhole calibration from CameraInfo. Returns an invalid calibration
// when K is not a usable 3x3 pinhole matrix. An empty D vector is treated as no
// distortion; a non-empty D must be finite.
CameraCalibration calibration_from_camera_info(
  const sensor_msgs::msg::CameraInfo & info);

// True when a frame timestamp must not be acted on: missing (stamp <= 0),
// older than max_age_ns, or further in the future than max_future_skew_ns.
bool frame_is_stale(
  std::int64_t stamp_ns, std::int64_t now_ns,
  std::int64_t max_age_ns, std::int64_t max_future_skew_ns);

}  // namespace perception_task_adapter
