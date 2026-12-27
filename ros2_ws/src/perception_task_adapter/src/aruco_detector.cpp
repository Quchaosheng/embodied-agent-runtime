#include "perception_task_adapter/aruco_detector.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <utility>
#include <vector>

namespace perception_task_adapter
{

ArucoDetector::ArucoDetector(double marker_size_m)
: dictionary_(cv::aruco::getPredefinedDictionary(cv::aruco::DICT_4X4_50)),
  marker_size_m_(marker_size_m)
{
  if (!std::isfinite(marker_size_m_) || marker_size_m_ <= 0.0) {
    throw std::invalid_argument("marker_size_m must be positive and finite");
  }
}

std::vector<DetectedMarker> ArucoDetector::detect(
  const cv::Mat & image,
  const CameraCalibration * calibration) const
{
  if (image.empty()) {
    return {};
  }

  std::vector<int> ids;
  std::vector<std::vector<cv::Point2f>> corners;
  cv::aruco::detectMarkers(image, dictionary_, corners, ids);

  const bool estimate_pose = calibration != nullptr && calibration->valid();
  std::vector<cv::Vec3d> rvecs;
  std::vector<cv::Vec3d> tvecs;
  if (estimate_pose && !ids.empty()) {
    cv::aruco::estimatePoseSingleMarkers(
      corners, static_cast<float>(marker_size_m_), calibration->camera_matrix,
      calibration->distortion_coefficients, rvecs, tvecs);
    if (rvecs.size() != ids.size() || tvecs.size() != ids.size()) {
      rvecs.clear();
      tvecs.clear();
    }
  }

  std::vector<DetectedMarker> markers;
  markers.reserve(ids.size());
  for (std::size_t index = 0; index < ids.size(); ++index) {
    if (corners[index].size() != 4U) {
      continue;
    }
    std::array<cv::Point2f, 4> marker_corners;
    std::copy_n(corners[index].begin(), marker_corners.size(), marker_corners.begin());
    DetectedMarker marker{ids[index], std::move(marker_corners), std::nullopt};
    if (estimate_pose && index < rvecs.size()) {
      marker.pose = make_marker_pose(rvecs[index], tvecs[index]);
    }
    markers.push_back(std::move(marker));
  }
  return markers;
}

}  // namespace perception_task_adapter
