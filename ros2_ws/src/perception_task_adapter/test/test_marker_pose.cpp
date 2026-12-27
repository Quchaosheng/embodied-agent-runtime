#include "perception_task_adapter/aruco_detector.hpp"
#include "perception_task_adapter/marker_pose.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>
#include <vector>

#include <opencv2/imgcodecs.hpp>

#include "marker_test_utils.hpp"

namespace
{

using perception_task_adapter::ArucoDetector;
using perception_task_adapter::CameraCalibration;
using perception_task_adapter::make_marker_pose;
using perception_task_adapter::MarkerPose;
using perception_task_adapter::ReachabilityPolicy;

CameraCalibration calibration_from_matrix(const cv::Matx33d & matrix)
{
  CameraCalibration calibration;
  calibration.camera_matrix = cv::Mat(matrix).clone();
  calibration.distortion_coefficients = cv::Mat::zeros(1, 5, CV_64FC1);
  return calibration;
}

TEST(MarkerPoseTest, RecordedImageYieldsAPoseNotJustAnId)
{
#ifdef PERCEPTION_X5_DEMO_IMAGE
  const cv::Mat image = cv::imread(PERCEPTION_X5_DEMO_IMAGE, cv::IMREAD_COLOR);
  ASSERT_FALSE(image.empty()) << "missing recorded demo image: " << PERCEPTION_X5_DEMO_IMAGE;
  // The X5 clip was recorded with an uncalibrated UVC camera, so these are
  // assumed pinhole intrinsics for the pose check, not calibration evidence.
  const double cx = static_cast<double>(image.cols) / 2.0;
  const double cy = static_cast<double>(image.rows) / 2.0;
  const CameraCalibration calibration =
    calibration_from_matrix(perception_test::pinhole(600.0, 600.0, cx, cy));
  ASSERT_TRUE(calibration.valid());

  ArucoDetector detector(0.1);
  const auto markers = detector.detect(image, &calibration);
  const auto found = std::find_if(
    markers.begin(), markers.end(),
    [](const auto & marker) {return marker.marker_id == 10;});
  ASSERT_NE(found, markers.end()) << "recorded X5 image should contain marker ID 10";
  ASSERT_TRUE(found->pose.has_value()) << "calibrated detection must estimate a pose";
  const MarkerPose & pose = *found->pose;
  EXPECT_TRUE(std::isfinite(pose.distance_m));
  EXPECT_GT(pose.distance_m, 0.02);
  EXPECT_LT(pose.distance_m, 20.0);
  EXPECT_TRUE(std::isfinite(pose.tilt_rad));
  EXPECT_GE(pose.tilt_rad, 0.0);
  EXPECT_LE(pose.tilt_rad, M_PI / 2.0 + 0.01);
  EXPECT_TRUE(std::isfinite(pose.yaw_rad));
#else
  GTEST_SKIP() << "PERCEPTION_X5_DEMO_IMAGE was not defined";
#endif
}

TEST(MarkerPoseTest, SyntheticKnownPoseIsRecoveredWithinTolerance)
{
  const cv::Matx33d camera_matrix = perception_test::pinhole(700.0, 700.0, 400.0, 300.0);
  // A marker facing the camera and tilted 0.35 rad about its horizontal axis.
  const cv::Vec3d rvec(M_PI - 0.35, 0.0, 0.0);
  const cv::Vec3d tvec(0.0, 0.0, 0.6);
  const double marker_size_m = 0.12;
  const cv::Mat image = perception_test::projected_marker_image(
    10, camera_matrix, rvec, tvec, marker_size_m);

  const CameraCalibration calibration = calibration_from_matrix(camera_matrix);
  ArucoDetector detector(marker_size_m);
  const auto markers = detector.detect(image, &calibration);
  ASSERT_EQ(markers.size(), 1U);
  ASSERT_EQ(markers.front().marker_id, 10);
  ASSERT_TRUE(markers.front().pose.has_value());
  const MarkerPose & pose = *markers.front().pose;

  const double expected_distance = cv::norm(tvec);
  EXPECT_NEAR(pose.distance_m, expected_distance, expected_distance * 0.15)
    << "estimated pose " << pose.tvec;
  EXPECT_NEAR(pose.tilt_rad, 0.35, 0.2);
  EXPECT_NEAR(pose.yaw_rad, 0.0, 0.2);

  // The default reachability gate accepts a marker seen at this pose.
  ReachabilityPolicy policy;
  EXPECT_EQ(policy.rejection(pose), "");
}

TEST(MarkerPoseTest, WithoutCalibrationOnlyTheIdIsAvailable)
{
  ArucoDetector detector(0.1);
  const auto markers = detector.detect(perception_test::marker_image(10));
  ASSERT_EQ(markers.size(), 1U);
  EXPECT_EQ(markers.front().marker_id, 10);
  EXPECT_FALSE(markers.front().pose.has_value());

  CameraCalibration invalid;
  const auto uncalibrated = detector.detect(perception_test::marker_image(10), &invalid);
  ASSERT_EQ(uncalibrated.size(), 1U);
  EXPECT_FALSE(uncalibrated.front().pose.has_value());
}

TEST(MarkerPoseTest, MarkerSizeMustBePositive)
{
  EXPECT_THROW(ArucoDetector(0.0), std::invalid_argument);
  EXPECT_THROW(ArucoDetector(-0.1), std::invalid_argument);
  EXPECT_THROW(ArucoDetector(std::nan("")), std::invalid_argument);
}

TEST(ReachabilityPolicyTest, RefusesMarkersOutsideTheEnvelopeWithReason)
{
  ReachabilityPolicy policy;
  EXPECT_EQ(policy.validate(), "");

  MarkerPose pose;
  pose.distance_m = 6.0;
  pose.tilt_rad = 0.1;
  EXPECT_NE(policy.rejection(pose).find("out of reach"), std::string::npos);

  pose.distance_m = 0.02;
  EXPECT_NE(policy.rejection(pose).find("too close"), std::string::npos);

  pose.distance_m = 1.0;
  pose.tilt_rad = 1.5;
  EXPECT_NE(policy.rejection(pose).find("too tilted"), std::string::npos);

  pose.tilt_rad = 0.2;
  EXPECT_EQ(policy.rejection(pose), "");

  pose.distance_m = std::nan("");
  EXPECT_NE(policy.rejection(pose).find("not finite"), std::string::npos);
}

TEST(ReachabilityPolicyTest, InvalidConfigurationIsReported)
{
  ReachabilityPolicy policy;
  policy.min_distance_m = 1.0;
  policy.max_distance_m = 0.5;
  EXPECT_FALSE(policy.validate().empty());
  policy.max_distance_m = 1.0;
  EXPECT_FALSE(policy.validate().empty());
  policy.min_distance_m = -0.1;
  policy.max_distance_m = 2.0;
  EXPECT_FALSE(policy.validate().empty());
  policy.min_distance_m = 0.1;
  policy.max_tilt_rad = 4.0;
  EXPECT_FALSE(policy.validate().empty());
}

TEST(MarkerPoseTest, DerivedAnglesFollowTheRotationAndTranslation)
{
  const MarkerPose front = make_marker_pose(
    cv::Vec3d(M_PI, 0.0, 0.0), cv::Vec3d(0.0, 0.0, 1.5));
  EXPECT_DOUBLE_EQ(front.distance_m, 1.5);
  EXPECT_NEAR(front.tilt_rad, 0.0, 1e-9);
  EXPECT_NEAR(front.yaw_rad, 0.0, 1e-9);

  // rvec = 0 is the marker's back facing the camera: a half turn away.
  const MarkerPose back = make_marker_pose(
    cv::Vec3d(0.0, 0.0, 0.0), cv::Vec3d(0.0, 0.0, 1.5));
  EXPECT_NEAR(back.tilt_rad, M_PI, 1e-9);

  const MarkerPose offset =
    make_marker_pose(cv::Vec3d(M_PI, 0.0, 0.0), cv::Vec3d(1.0, 0.0, 1.0));
  EXPECT_NEAR(offset.distance_m, std::sqrt(2.0), 1e-9);
  EXPECT_NEAR(offset.yaw_rad, M_PI / 4.0, 1e-9);

  const MarkerPose tilted =
    make_marker_pose(cv::Vec3d(M_PI - 0.5, 0.0, 0.0), cv::Vec3d(0.0, 0.0, 1.0));
  EXPECT_NEAR(tilted.tilt_rad, 0.5, 1e-9);
}

}  // namespace
