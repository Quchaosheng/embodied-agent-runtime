#pragma once

#include <cmath>
#include <string>

#include <opencv2/core.hpp>

namespace perception_task_adapter
{

// Pose of one detected marker in the camera frame.
//
// `rvec`/`tvec` are the OpenCV PnP solution for the marker's centre; the derived
// scalar fields are what a reachability gate and a log line need. `tilt_rad` is
// the angle between the marker face normal (the side facing the camera) and the
// optical axis: 0 is a fronto-parallel marker, pi/2 would be edge-on. OpenCV's
// ArUco object frame has z pointing out of the back of the marker, so a
// fronto-parallel marker has rvec ~ (pi, 0, 0).
struct MarkerPose
{
  cv::Vec3d rvec{0.0, 0.0, 0.0};
  cv::Vec3d tvec{0.0, 0.0, 0.0};
  double distance_m{0.0};
  double yaw_rad{0.0};
  double tilt_rad{0.0};
};

// Pinhole intrinsics plus distortion coefficients, as published on CameraInfo.
struct CameraCalibration
{
  cv::Mat camera_matrix;
  cv::Mat distortion_coefficients;

  bool valid() const
  {
    return camera_matrix.rows == 3 && camera_matrix.cols == 3 &&
           camera_matrix.type() == CV_64FC1 &&
           distortion_coefficients.type() == CV_64FC1 &&
           distortion_coefficients.isContinuous();
  }
};

struct ReachabilityPolicy
{
  double min_distance_m{0.05};
  double max_distance_m{5.0};
  double max_tilt_rad{1.0471975511965976};

  // Empty when valid; otherwise why the configured gate is unusable.
  std::string validate() const;

  // Empty when the pose is reachable; otherwise the reason it is refused.
  // A marker outside the gate must not start a workflow even though its id is
  // visible: "seen" and "reachable" are different facts.
  std::string rejection(const MarkerPose & pose) const;
};

MarkerPose make_marker_pose(const cv::Vec3d & rvec, const cv::Vec3d & tvec);

double marker_yaw_rad(const cv::Vec3d & tvec);

double marker_tilt_rad(const cv::Vec3d & rvec);

}  // namespace perception_task_adapter
