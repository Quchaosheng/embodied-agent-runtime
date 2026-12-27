#include "perception_task_adapter/image_input.hpp"

#include <cmath>
#include <cstddef>
#include <stdexcept>

#include <opencv2/imgproc.hpp>

namespace perception_task_adapter
{

namespace
{
constexpr std::size_t kMaxImagePixels = 7680U * 4320U;
}

cv::Mat image_to_mat(const sensor_msgs::msg::Image & message)
{
  if (message.width == 0 || message.height == 0) {
    throw std::invalid_argument("image has zero width or height");
  }
  const std::size_t pixels =
    static_cast<std::size_t>(message.width) * static_cast<std::size_t>(message.height);
  if (pixels > kMaxImagePixels) {
    throw std::invalid_argument("image exceeds the supported pixel count");
  }

  int channels = 0;
  int conversion = -1;
  if (message.encoding == "bgr8") {
    channels = 3;
  } else if (message.encoding == "rgb8") {
    channels = 3;
    conversion = cv::COLOR_RGB2BGR;
  } else if (message.encoding == "bgra8") {
    channels = 4;
  } else if (message.encoding == "rgba8") {
    channels = 4;
    conversion = cv::COLOR_RGBA2BGRA;
  } else if (message.encoding == "mono8") {
    channels = 1;
  } else {
    throw std::invalid_argument("unsupported image encoding: " + message.encoding);
  }

  const std::size_t row_bytes =
    static_cast<std::size_t>(message.width) * static_cast<std::size_t>(channels);
  if (message.step < row_bytes) {
    throw std::invalid_argument("image step is smaller than one row");
  }
  if (message.data.size() < message.step * static_cast<std::size_t>(message.height)) {
    throw std::invalid_argument("image data is shorter than step * height");
  }

  // Copy out of the message buffer before returning; the caller keeps the Mat
  // after the message is gone.
  cv::Mat view(
    static_cast<int>(message.height), static_cast<int>(message.width), CV_8UC(channels),
    const_cast<std::uint8_t *>(message.data.data()), message.step);
  cv::Mat owned;
  view.copyTo(owned);
  if (conversion != -1) {
    cv::Mat converted;
    cv::cvtColor(owned, converted, conversion);
    owned = converted;
  }
  return owned;
}

CameraCalibration calibration_from_camera_info(
  const sensor_msgs::msg::CameraInfo & info)
{
  CameraCalibration calibration;
  const auto & k = info.k;
  const double fx = k[0];
  const double fy = k[4];
  const double cx = k[2];
  const double cy = k[5];
  if (!std::isfinite(fx) || !std::isfinite(fy) || !std::isfinite(cx) ||
    !std::isfinite(cy) || fx <= 0.0 || fy <= 0.0)
  {
    return calibration;
  }
  calibration.camera_matrix = (cv::Mat_<double>(3, 3) <<
    k[0], k[1], k[2],
    k[3], k[4], k[5],
    k[6], k[7], k[8]);
  if (!calibration.camera_matrix.isContinuous()) {
    calibration.camera_matrix = calibration.camera_matrix.clone();
  }

  if (info.d.empty()) {
    calibration.distortion_coefficients = cv::Mat::zeros(1, 5, CV_64FC1);
  } else {
    std::vector<double> coefficients(info.d.begin(), info.d.end());
    for (const double value : coefficients) {
      if (!std::isfinite(value)) {
        calibration.camera_matrix.release();
        return calibration;
      }
    }
    calibration.distortion_coefficients =
      cv::Mat(1, static_cast<int>(coefficients.size()), CV_64FC1,
        coefficients.data()).clone();
  }
  return calibration;
}

bool frame_is_stale(
  std::int64_t stamp_ns, std::int64_t now_ns,
  std::int64_t max_age_ns, std::int64_t max_future_skew_ns)
{
  if (stamp_ns <= 0) {
    return true;
  }
  if (max_age_ns < 0 || max_future_skew_ns < 0) {
    return true;
  }
  if (stamp_ns > now_ns + max_future_skew_ns) {
    return true;
  }
  return now_ns - stamp_ns > max_age_ns;
}

}  // namespace perception_task_adapter
