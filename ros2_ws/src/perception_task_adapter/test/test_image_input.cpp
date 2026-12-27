#include "perception_task_adapter/image_input.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace
{

using perception_task_adapter::calibration_from_camera_info;
using perception_task_adapter::frame_is_stale;
using perception_task_adapter::image_to_mat;

sensor_msgs::msg::Image image_message(
  const std::string & encoding, std::uint32_t width, std::uint32_t height,
  std::uint32_t step, std::vector<std::uint8_t> data)
{
  sensor_msgs::msg::Image message;
  message.encoding = encoding;
  message.width = width;
  message.height = height;
  message.step = step;
  message.data = std::move(data);
  return message;
}

sensor_msgs::msg::CameraInfo camera_info(
  double fx, double fy, double cx, double cy, std::vector<double> distortion = {})
{
  sensor_msgs::msg::CameraInfo info;
  info.k = {fx, 0.0, cx, 0.0, fy, cy, 0.0, 0.0, 1.0};
  info.d = std::move(distortion);
  return info;
}

TEST(ImageInputTest, ConvertsBgrAndMonoIntoOwningMatrices)
{
  const auto bgr = image_message("bgr8", 2, 1, 6, {1, 2, 3, 4, 5, 6});
  const cv::Mat bgr_mat = image_to_mat(bgr);
  EXPECT_EQ(bgr_mat.rows, 1);
  EXPECT_EQ(bgr_mat.cols, 2);
  EXPECT_EQ(bgr_mat.channels(), 3);
  EXPECT_EQ(bgr_mat.type(), CV_8UC3);
  EXPECT_EQ(bgr_mat.at<cv::Vec3b>(0, 0), (cv::Vec3b{1, 2, 3}));

  const auto mono = image_message("mono8", 3, 1, 3, {7, 8, 9});
  const cv::Mat mono_mat = image_to_mat(mono);
  EXPECT_EQ(mono_mat.channels(), 1);
  EXPECT_EQ(mono_mat.at<std::uint8_t>(0, 2), 9U);

  // With row padding the Mat must not include the padding bytes.
  const auto padded = image_message("mono8", 2, 2, 4, {1, 2, 0, 0, 3, 4, 0, 0});
  const cv::Mat padded_mat = image_to_mat(padded);
  EXPECT_EQ(padded_mat.rows, 2);
  EXPECT_EQ(padded_mat.cols, 2);
  EXPECT_EQ(padded_mat.at<std::uint8_t>(1, 0), 3U);
  EXPECT_EQ(padded_mat.at<std::uint8_t>(1, 1), 4U);
}

TEST(ImageInputTest, ConvertsRgbAndRgbaChannelOrder)
{
  const auto rgb = image_message("rgb8", 1, 1, 3, {10, 20, 30});
  const cv::Mat rgb_mat = image_to_mat(rgb);
  EXPECT_EQ(rgb_mat.at<cv::Vec3b>(0, 0), (cv::Vec3b{30, 20, 10}));

  const auto rgba = image_message("rgba8", 1, 1, 4, {10, 20, 30, 255});
  const cv::Mat rgba_mat = image_to_mat(rgba);
  EXPECT_EQ(rgba_mat.channels(), 4);
  EXPECT_EQ(rgba_mat.at<cv::Vec4b>(0, 0), (cv::Vec4b{30, 20, 10, 255}));
}

TEST(ImageInputTest, RejectsUnsupportedOrTruncatedMessages)
{
  EXPECT_THROW(
    image_to_mat(image_message("16UC1", 1, 1, 2, {0, 0})), std::invalid_argument);
  EXPECT_THROW(
    image_to_mat(image_message("bgr8", 2, 1, 5, {1, 2, 3, 4, 5})),
    std::invalid_argument);
  EXPECT_THROW(
    image_to_mat(image_message("bgr8", 2, 2, 6, {1, 2, 3, 4, 5})),
    std::invalid_argument);
  EXPECT_THROW(
    image_to_mat(image_message("bgr8", 0, 1, 0, {})), std::invalid_argument);
  // A 4K-sized declaration with no data must be refused before allocating.
  EXPECT_THROW(
    image_to_mat(image_message("mono8", 8000, 5000, 8000, {})),
    std::invalid_argument);
}

TEST(ImageInputTest, BuildsCalibrationFromCameraInfo)
{
  const auto valid = calibration_from_camera_info(
    camera_info(600.0, 600.0, 320.0, 240.0));
  ASSERT_TRUE(valid.valid());
  EXPECT_DOUBLE_EQ(valid.camera_matrix.at<double>(0, 0), 600.0);
  EXPECT_DOUBLE_EQ(valid.camera_matrix.at<double>(1, 2), 240.0);
  EXPECT_EQ(valid.distortion_coefficients.total(), 5U);

  const auto distorted = calibration_from_camera_info(
    camera_info(600.0, 600.0, 320.0, 240.0, {0.1, -0.2, 0.0, 0.0, 0.05}));
  ASSERT_TRUE(distorted.valid());
  EXPECT_EQ(distorted.distortion_coefficients.total(), 5U);

  EXPECT_FALSE(calibration_from_camera_info(
    camera_info(0.0, 600.0, 320.0, 240.0)).valid());
  EXPECT_FALSE(calibration_from_camera_info(
    camera_info(600.0, 600.0, 320.0, 240.0,
      {std::numeric_limits<double>::quiet_NaN()})).valid());
}

TEST(ImageInputTest, RefusesMissingStaleAndFutureTimestamps)
{
  constexpr std::int64_t kSecond = 1'000'000'000;
  constexpr std::int64_t kNow = 10 * kSecond;
  constexpr std::int64_t kMaxAge = 2 * kSecond;
  constexpr std::int64_t kSkew = 100'000'000;

  EXPECT_TRUE(frame_is_stale(0, kNow, kMaxAge, kSkew));
  EXPECT_TRUE(frame_is_stale(kNow - 2 * kSecond - 1, kNow, kMaxAge, kSkew));
  EXPECT_FALSE(frame_is_stale(kNow - 2 * kSecond, kNow, kMaxAge, kSkew));
  EXPECT_FALSE(frame_is_stale(kNow, kNow, kMaxAge, kSkew));
  EXPECT_FALSE(frame_is_stale(kNow + kSkew, kNow, kMaxAge, kSkew));
  EXPECT_TRUE(frame_is_stale(kNow + kSkew + 1, kNow, kMaxAge, kSkew));
  EXPECT_TRUE(frame_is_stale(kNow, kNow, -1, kSkew));
}

}  // namespace
