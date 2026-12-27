#pragma once

#include <array>
#include <cmath>
#include <string>
#include <vector>

#include <opencv2/aruco.hpp>
#include <opencv2/calib3d.hpp>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

namespace perception_test
{

inline cv::Mat marker_image(int marker_id)
{
  const auto dictionary = cv::aruco::getPredefinedDictionary(cv::aruco::DICT_4X4_50);
  cv::Mat marker;
  cv::aruco::drawMarker(dictionary, marker_id, 300, marker);
  cv::Mat canvas(400, 400, CV_8UC1, cv::Scalar(255));
  marker.copyTo(canvas(cv::Rect(50, 50, marker.cols, marker.rows)));
  return canvas;
}

// Render a marker at a known camera-frame pose so a pose estimate can be
// compared with the ground truth that produced the image.
inline cv::Mat projected_marker_image(
  int marker_id,
  const cv::Matx33d & camera_matrix,
  const cv::Vec3d & rvec,
  const cv::Vec3d & tvec,
  double marker_size_m,
  int width = 800,
  int height = 600)
{
  const auto dictionary = cv::aruco::getPredefinedDictionary(cv::aruco::DICT_4X4_50);
  cv::Mat texture;
  cv::aruco::drawMarker(dictionary, marker_id, 600, texture);

  const double half = marker_size_m / 2.0;
  std::vector<cv::Point3d> object_points{
    {-half, half, 0.0},
    {half, half, 0.0},
    {half, -half, 0.0},
    {-half, -half, 0.0},
  };
  std::vector<cv::Point2d> projected;
  cv::projectPoints(
    object_points, rvec, tvec, cv::Mat(camera_matrix),
    cv::Mat::zeros(1, 5, CV_64FC1), projected);

  std::vector<cv::Point2f> source{
    {0.0F, 0.0F},
    {static_cast<float>(texture.cols), 0.0F},
    {static_cast<float>(texture.cols), static_cast<float>(texture.rows)},
    {0.0F, static_cast<float>(texture.rows)},
  };
  std::vector<cv::Point2f> destination;
  destination.reserve(projected.size());
  for (const auto & point : projected) {
    destination.emplace_back(static_cast<float>(point.x), static_cast<float>(point.y));
  }
  const cv::Mat homography = cv::getPerspectiveTransform(source, destination);
  cv::Mat rendered;
  cv::warpPerspective(
    texture, rendered, homography, cv::Size(width, height), cv::INTER_LINEAR,
    cv::BORDER_CONSTANT, cv::Scalar(255));
  return rendered;
}

inline cv::Matx33d pinhole(double fx, double fy, double cx, double cy)
{
  return cv::Matx33d(fx, 0.0, cx, 0.0, fy, cy, 0.0, 0.0, 1.0);
}

}  // namespace perception_test
