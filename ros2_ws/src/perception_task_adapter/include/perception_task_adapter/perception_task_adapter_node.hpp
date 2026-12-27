#pragma once

#include <cstdint>
#include <memory>
#include <optional>

#include <opencv2/core.hpp>
#include <rclcpp/rclcpp.hpp>
#include <sensor_msgs/msg/camera_info.hpp>
#include <sensor_msgs/msg/image.hpp>

#include "perception_task_adapter/marker_pose.hpp"

namespace perception_task_adapter
{

class PerceptionTaskAdapterNode : public rclcpp::Node
{
public:
  explicit PerceptionTaskAdapterNode(const rclcpp::NodeOptions & options = rclcpp::NodeOptions{});
  ~PerceptionTaskAdapterNode() override;

  bool process_frame(const cv::Mat & frame, bool immediate);
  // `stamp_ns` is the image header timestamp; 0 means "no header" (file or
  // V4L2 fallback) and the request identity falls back to wall time.
  bool process_frame(const cv::Mat & frame, bool immediate, std::int64_t stamp_ns);

  // Convert, freshness-check and process one sensor_msgs/Image. A stale header
  // timestamp is refused without touching the trigger streak.
  bool process_image_message(
    const sensor_msgs::msg::Image & message, std::int64_t now_ns);

  // Install pinhole calibration used to estimate marker pose. Invalid input is
  // ignored so a malformed CameraInfo cannot replace a working calibration.
  void set_camera_calibration(const CameraCalibration & calibration);
  void update_calibration_from_message(
    const sensor_msgs::msg::CameraInfo & message);

  int run_image();
  int run_camera();
  int run_topic();
  void cancel_active();
  // Stop the input loop without cancelling an accepted goal (callers cancel
  // explicitly through cancel_active()); main uses it for topic shutdown.
  void stop();
  bool finished() const;
  int exit_code() const;
  std::optional<MarkerPose> last_trigger_pose() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace perception_task_adapter
