#include "perception_task_adapter/marker_pose.hpp"

#include <algorithm>
#include <cmath>
#include <sstream>

#include <opencv2/calib3d.hpp>

namespace perception_task_adapter
{

namespace
{
constexpr double kPi = 3.14159265358979323846;
}

MarkerPose make_marker_pose(const cv::Vec3d & rvec, const cv::Vec3d & tvec)
{
  MarkerPose pose;
  pose.rvec = rvec;
  pose.tvec = tvec;
  pose.distance_m = std::sqrt(tvec[0] * tvec[0] + tvec[1] * tvec[1] + tvec[2] * tvec[2]);
  pose.yaw_rad = marker_yaw_rad(tvec);
  pose.tilt_rad = marker_tilt_rad(rvec);
  return pose;
}

double marker_yaw_rad(const cv::Vec3d & tvec)
{
  return std::atan2(tvec[0], tvec[2]);
}

double marker_tilt_rad(const cv::Vec3d & rvec)
{
  cv::Matx33d rotation;
  cv::Rodrigues(rvec, rotation);
  // OpenCV's ArUco object frame has z pointing out of the marker away from the
  // camera, so a fronto-parallel marker read by estimatePoseSingleMarkers has
  // rvec ~ (pi, 0, 0). The face normal toward the camera is -R * (0, 0, 1);
  // its z component is therefore -R(2, 2).
  const double facing_z = std::clamp(-rotation(2, 2), -1.0, 1.0);
  return std::acos(facing_z);
}

std::string ReachabilityPolicy::validate() const
{
  if (!std::isfinite(min_distance_m) || !std::isfinite(max_distance_m) ||
    !std::isfinite(max_tilt_rad))
  {
    return "marker reachability bounds must be finite";
  }
  if (min_distance_m < 0.0 || max_distance_m <= 0.0 || max_distance_m <= min_distance_m) {
    return "max_marker_distance_m must be greater than min_marker_distance_m >= 0";
  }
  if (max_tilt_rad < 0.0 || max_tilt_rad > kPi) {
    return "max_marker_tilt_deg must be in [0, 180]";
  }
  return {};
}

std::string ReachabilityPolicy::rejection(const MarkerPose & pose) const
{
  if (!std::isfinite(pose.distance_m) || !std::isfinite(pose.tilt_rad)) {
    return "marker pose is not finite";
  }
  if (pose.distance_m < min_distance_m) {
    std::ostringstream message;
    message << "marker is too close (" << pose.distance_m << " m < " << min_distance_m << " m)";
    return message.str();
  }
  if (pose.distance_m > max_distance_m) {
    std::ostringstream message;
    message << "marker is out of reach (" << pose.distance_m << " m > " << max_distance_m << " m)";
    return message.str();
  }
  if (pose.tilt_rad > max_tilt_rad) {
    std::ostringstream message;
    message << "marker is too tilted (" << pose.tilt_rad << " rad > " << max_tilt_rad << " rad)";
    return message.str();
  }
  return {};
}

}  // namespace perception_task_adapter
