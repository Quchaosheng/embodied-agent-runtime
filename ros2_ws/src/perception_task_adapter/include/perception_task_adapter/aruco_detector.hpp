#pragma once

#include <array>
#include <optional>
#include <vector>

#include <opencv2/aruco.hpp>

#include "perception_task_adapter/marker_pose.hpp"

namespace perception_task_adapter
{

struct DetectedMarker
{
  int marker_id;
  std::array<cv::Point2f, 4> corners;
  // Present only when a valid camera calibration was supplied.
  std::optional<MarkerPose> pose;
};

class ArucoDetector
{
public:
  explicit ArucoDetector(double marker_size_m = 0.1);

  std::vector<DetectedMarker> detect(
    const cv::Mat & image,
    const CameraCalibration * calibration = nullptr) const;

private:
  cv::Ptr<cv::aruco::Dictionary> dictionary_;
  double marker_size_m_;
};

}  // namespace perception_task_adapter
