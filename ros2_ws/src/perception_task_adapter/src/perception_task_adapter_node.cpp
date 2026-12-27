#include "perception_task_adapter/perception_task_adapter_node.hpp"

#include "perception_task_adapter/aruco_detector.hpp"
#include "perception_task_adapter/image_input.hpp"
#include "perception_task_adapter/marker_trigger.hpp"
#include "robot_task_interfaces/action/execute_workflow.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/videoio.hpp>
#include <rclcpp_action/rclcpp_action.hpp>

namespace perception_task_adapter
{

using ExecuteWorkflow = robot_task_interfaces::action::ExecuteWorkflow;
using GoalHandle = rclcpp_action::ClientGoalHandle<ExecuteWorkflow>;

struct PerceptionTaskAdapterNode::Impl
{
  explicit Impl(PerceptionTaskAdapterNode & owner)
  : owner(owner)
  {
    input_mode = owner.declare_parameter<std::string>("input_mode", "image");
    image_path = owner.declare_parameter<std::string>("image_path", "");
    image_topic = owner.declare_parameter<std::string>("image_topic", "image_raw");
    camera_info_topic =
      owner.declare_parameter<std::string>("camera_info_topic", "camera_info");
    const auto camera_index_value = owner.declare_parameter<std::int64_t>("camera_index", 0);
    const auto marker_ids = owner.declare_parameter<std::vector<std::int64_t>>(
      "marker_ids", {10, 20});
    const auto workflow_ids = owner.declare_parameter<std::vector<std::string>>(
      "workflow_ids", {"single_task", "ready_then_task"});
    const auto target_ids = owner.declare_parameter<std::vector<std::string>>(
      "target_ids", {"dock_a", "home"});
    allowed_duration_ms = owner.declare_parameter<std::int64_t>("allowed_duration_ms", 3000);
    const auto confirm_frames_value = owner.declare_parameter<std::int64_t>("confirm_frames", 3);
    const auto rearm_missing_frames_value = owner.declare_parameter<std::int64_t>(
      "rearm_missing_frames", 5);
    marker_size_m = owner.declare_parameter<double>("marker_size_m", 0.1);
    reachability.min_distance_m =
      owner.declare_parameter<double>("min_marker_distance_m", 0.05);
    reachability.max_distance_m =
      owner.declare_parameter<double>("max_marker_distance_m", 5.0);
    const auto max_tilt_deg = owner.declare_parameter<double>("max_marker_tilt_deg", 60.0);
    require_calibration = owner.declare_parameter<bool>("require_calibration", false);
    max_image_age_ms =
      owner.declare_parameter<std::int64_t>("max_image_age_ms", 2000);
    max_image_future_skew_ms =
      owner.declare_parameter<std::int64_t>("max_image_future_skew_ms", 100);

    if (input_mode != "image" && input_mode != "camera" && input_mode != "topic") {
      throw std::invalid_argument("input_mode must be image, camera, or topic");
    }
    if (camera_index_value < 0 ||
      camera_index_value > std::numeric_limits<int>::max())
    {
      throw std::invalid_argument("camera_index must be a nonnegative int");
    }
    camera_index = static_cast<int>(camera_index_value);
    if (input_mode == "image" && image_path.empty()) {
      throw std::invalid_argument("image_path must not be empty in image mode");
    }
    if (input_mode == "topic" &&
      (image_topic.empty() || camera_info_topic.empty()))
    {
      throw std::invalid_argument(
              "image_topic and camera_info_topic must not be empty in topic mode");
    }
    if (allowed_duration_ms <= 0 ||
      allowed_duration_ms > static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()) *
      1000 + 999)
    {
      throw std::invalid_argument("allowed_duration_ms is outside ROS Duration range");
    }
    if (confirm_frames_value <= 0 || rearm_missing_frames_value <= 0) {
      throw std::invalid_argument("confirmation and rearm frame counts must be positive");
    }
    if (!std::isfinite(marker_size_m) || marker_size_m <= 0.0) {
      throw std::invalid_argument("marker_size_m must be positive and finite");
    }
    if (!std::isfinite(max_tilt_deg) || max_tilt_deg < 0.0 || max_tilt_deg > 180.0) {
      throw std::invalid_argument("max_marker_tilt_deg must be in [0, 180]");
    }
    reachability.max_tilt_rad = max_tilt_deg * 3.14159265358979323846 / 180.0;
    const auto reachability_error = reachability.validate();
    if (!reachability_error.empty()) {
      throw std::invalid_argument(reachability_error);
    }
    if (max_image_age_ms <= 0) {
      throw std::invalid_argument("max_image_age_ms must be positive");
    }
    if (max_image_future_skew_ms < 0) {
      throw std::invalid_argument("max_image_future_skew_ms must not be negative");
    }

    if (marker_ids.empty() || marker_ids.size() != workflow_ids.size() ||
      marker_ids.size() != target_ids.size())
    {
      throw std::invalid_argument(
              "marker_ids, workflow_ids, and target_ids must have equal nonzero length");
    }

    std::vector<MarkerMapping> mappings;
    mappings.reserve(marker_ids.size());
    for (std::size_t index = 0; index < marker_ids.size(); ++index) {
      if (marker_ids[index] < std::numeric_limits<int>::min() ||
        marker_ids[index] > std::numeric_limits<int>::max())
      {
        throw std::invalid_argument("marker_id is outside int range");
      }
      mappings.push_back(
        {
          static_cast<int>(marker_ids[index]), workflow_ids[index], target_ids[index]});
    }
    const auto validation = MarkerTrigger::validate(
      mappings, static_cast<std::size_t>(confirm_frames_value),
      static_cast<std::size_t>(rearm_missing_frames_value));
    if (!validation.empty()) {
      throw std::invalid_argument(validation);
    }

    trigger = std::make_unique<MarkerTrigger>(
      std::move(mappings), static_cast<std::size_t>(confirm_frames_value),
      static_cast<std::size_t>(rearm_missing_frames_value));
    detector = std::make_unique<ArucoDetector>(marker_size_m);
    action_client = rclcpp_action::create_client<ExecuteWorkflow>(&owner, "execute_workflow");

    if (input_mode == "topic") {
      image_subscription = owner.create_subscription<sensor_msgs::msg::Image>(
        image_topic, 10,
        [this](sensor_msgs::msg::Image::ConstSharedPtr message) {
          handle_image(std::move(message));
        });
      camera_info_subscription = owner.create_subscription<sensor_msgs::msg::CameraInfo>(
        camera_info_topic, 10,
        [this](sensor_msgs::msg::CameraInfo::ConstSharedPtr message) {
          handle_camera_info(std::move(message));
        });
    }
  }

  void handle_image(sensor_msgs::msg::Image::ConstSharedPtr message)
  {
    if (!message) {
      return;
    }
    std::lock_guard<std::mutex> lock(frame_mutex);
    pending_image = std::move(message);
  }

  void handle_camera_info(sensor_msgs::msg::CameraInfo::ConstSharedPtr message)
  {
    if (!message) {
      return;
    }
    const CameraCalibration parsed = calibration_from_camera_info(*message);
    if (!parsed.valid()) {
      bool report = false;
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (!invalid_calibration_reported) {
          invalid_calibration_reported = true;
          report = true;
        }
      }
      if (report) {
        RCLCPP_WARN(
          owner.get_logger(),
          "Ignoring CameraInfo on %s: K does not describe a usable pinhole camera",
          camera_info_topic.c_str());
      }
      return;
    }
    owner.set_camera_calibration(parsed);
  }

  void finish_locked(int code)
  {
    active = false;
    goal_handle.reset();
    trigger->on_terminal();
    if (input_mode == "image") {
      finished = true;
      exit_code = code;
    }
  }

  void stop_locked(int code)
  {
    // Stops the input loop only. The goal handle stays owned here so the exit
    // path can still cancel a workflow that was already accepted; releasing it
    // first made cancel_active() return early and leave that workflow running.
    finished = true;
    exit_code = code;
  }

  void goal_response(const GoalHandle::SharedPtr & handle)
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!handle) {
      RCLCPP_ERROR(owner.get_logger(), "ExecuteWorkflow goal rejected");
      finish_locked(2);
      return;
    }
    goal_handle = handle;
    RCLCPP_INFO(owner.get_logger(), "ExecuteWorkflow goal accepted");
  }

  void feedback(
    GoalHandle::SharedPtr,
    const std::shared_ptr<const ExecuteWorkflow::Feedback> feedback_message)
  {
    RCLCPP_DEBUG(
      owner.get_logger(), "ExecuteWorkflow feedback active_node=%s progress=%.3f",
      feedback_message->active_node.c_str(), feedback_message->progress);
  }

  void result(const GoalHandle::WrappedResult & wrapped_result)
  {
    std::lock_guard<std::mutex> lock(mutex);
    const bool completed = wrapped_result.code == rclcpp_action::ResultCode::SUCCEEDED &&
      wrapped_result.result &&
      wrapped_result.result->outcome == ExecuteWorkflow::Result::COMPLETED;
    if (completed) {
      RCLCPP_INFO(
        owner.get_logger(), "ExecuteWorkflow result code=%d outcome=%u error_code=%u message=%s",
        static_cast<int>(wrapped_result.code), wrapped_result.result->outcome,
        wrapped_result.result->error_code, wrapped_result.result->message.c_str());
    } else if (wrapped_result.result) {
      RCLCPP_ERROR(
        owner.get_logger(), "ExecuteWorkflow result code=%d outcome=%u error_code=%u message=%s",
        static_cast<int>(wrapped_result.code), wrapped_result.result->outcome,
        wrapped_result.result->error_code, wrapped_result.result->message.c_str());
    } else {
      RCLCPP_ERROR(owner.get_logger(), "ExecuteWorkflow returned no result");
    }
    finish_locked(completed ? 0 : 3);
  }

  PerceptionTaskAdapterNode & owner;
  std::string input_mode;
  std::string image_path;
  std::string image_topic;
  std::string camera_info_topic;
  int camera_index{0};
  std::int64_t allowed_duration_ms{0};
  std::uint64_t sequence{0};
  bool active{false};
  bool finished{false};
  int exit_code{5};
  std::mutex mutex;
  std::mutex frame_mutex;
  sensor_msgs::msg::Image::ConstSharedPtr pending_image;
  CameraCalibration calibration;
  bool invalid_calibration_reported{false};
  bool require_calibration{false};
  std::int64_t max_image_age_ms{2000};
  std::int64_t max_image_future_skew_ms{100};
  double marker_size_m{0.1};
  ReachabilityPolicy reachability;
  std::optional<MarkerPose> last_event_pose;
  std::unique_ptr<ArucoDetector> detector;
  std::unique_ptr<MarkerTrigger> trigger;
  rclcpp_action::Client<ExecuteWorkflow>::SharedPtr action_client;
  rclcpp::Subscription<sensor_msgs::msg::Image>::SharedPtr image_subscription;
  rclcpp::Subscription<sensor_msgs::msg::CameraInfo>::SharedPtr camera_info_subscription;
  GoalHandle::SharedPtr goal_handle;
};

PerceptionTaskAdapterNode::PerceptionTaskAdapterNode(const rclcpp::NodeOptions & options)
: Node("perception_task_adapter", options), impl_(std::make_unique<Impl>(*this))
{
}

PerceptionTaskAdapterNode::~PerceptionTaskAdapterNode() = default;

bool PerceptionTaskAdapterNode::process_frame(const cv::Mat & frame, bool immediate)
{
  return process_frame(frame, immediate, 0);
}

bool PerceptionTaskAdapterNode::process_frame(
  const cv::Mat & frame, bool immediate, std::int64_t stamp_ns)
{
  // While a workflow runs the trigger discards every observation anyway, so
  // detecting here only burns CPU. The frame is still consumed by the caller,
  // and the trigger state is still reset through observe() below.
  bool workflow_active = false;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    workflow_active = impl_->active;
  }

  std::vector<int> visible_ids;
  std::map<int, MarkerPose> poses;
  if (!workflow_active) {
    CameraCalibration calibration;
    bool calibrated = false;
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (impl_->calibration.valid()) {
        calibration = impl_->calibration;
        calibrated = true;
      }
    }
    std::vector<DetectedMarker> detections;
    try {
      detections = impl_->detector->detect(frame, calibrated ? &calibration : nullptr);
    } catch (const cv::Exception & error) {
      RCLCPP_ERROR(get_logger(), "ArUco detection failed: %s", error.what());
      std::lock_guard<std::mutex> lock(impl_->mutex);
      impl_->stop_locked(2);
      return false;
    }
    visible_ids.reserve(detections.size());
    for (const auto & detection : detections) {
      if (detection.pose) {
        const std::string reason = impl_->reachability.rejection(*detection.pose);
        if (!reason.empty()) {
          RCLCPP_WARN(
            get_logger(), "marker_id=%d ignored: %s", detection.marker_id, reason.c_str());
          continue;
        }
        poses.emplace(detection.marker_id, *detection.pose);
      }
      visible_ids.push_back(detection.marker_id);
    }
  }

  std::optional<TriggerEvent> event;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->finished) {
      return false;
    }
    event = impl_->trigger->observe(visible_ids, impl_->active, immediate);
    if (!event) {
      return false;
    }
    const auto pose = poses.find(event->mapping.marker_id);
    if (pose != poses.end()) {
      event->pose = pose->second;
      impl_->last_event_pose = pose->second;
    }
    impl_->active = true;
    ++impl_->sequence;
  }

  using namespace std::chrono_literals;
  if (!impl_->action_client->wait_for_action_server(5s)) {
    RCLCPP_ERROR(get_logger(), "ExecuteWorkflow server unavailable after 5 seconds");
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->finish_locked(1);
    return false;
  }

  // An image header timestamp is the frame's real time; fall back to wall time
  // only for the file/V4L2 sources, which have no header.
  const auto timestamp_ms = stamp_ns > 0 ?
    static_cast<std::uint64_t>(stamp_ns / 1000000) :
    static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  ExecuteWorkflow::Goal goal;
  goal.request_id = "aruco-" + std::to_string(event->mapping.marker_id) + "-" +
    std::to_string(timestamp_ms) + "-" + std::to_string(impl_->sequence);
  goal.workflow_id = event->mapping.workflow_id;
  goal.task_id = goal.request_id;
  goal.target_id = event->mapping.target_id;
  goal.allowed_duration.sec = static_cast<std::int32_t>(impl_->allowed_duration_ms / 1000);
  goal.allowed_duration.nanosec = static_cast<std::uint32_t>(
    (impl_->allowed_duration_ms % 1000) * 1000000);
  if (event->pose) {
    RCLCPP_INFO(
      get_logger(),
      "marker_id=%d workflow=%s target=%s distance_m=%.3f tilt_rad=%.3f yaw_rad=%.3f",
      event->mapping.marker_id, event->mapping.workflow_id.c_str(),
      event->mapping.target_id.c_str(), event->pose->distance_m,
      event->pose->tilt_rad, event->pose->yaw_rad);
  } else {
    RCLCPP_INFO(
      get_logger(),
      "marker_id=%d workflow=%s target=%s pose=unavailable (no calibration)",
      event->mapping.marker_id, event->mapping.workflow_id.c_str(),
      event->mapping.target_id.c_str());
  }

  rclcpp_action::Client<ExecuteWorkflow>::SendGoalOptions options;
  options.goal_response_callback = [this](const GoalHandle::SharedPtr & handle) {
      impl_->goal_response(handle);
    };
  options.feedback_callback = [this](
    GoalHandle::SharedPtr handle,
    const std::shared_ptr<const ExecuteWorkflow::Feedback> feedback_message) {
      impl_->feedback(handle, feedback_message);
    };
  options.result_callback = [this](const GoalHandle::WrappedResult & wrapped_result) {
      impl_->result(wrapped_result);
    };

  try {
    impl_->action_client->async_send_goal(goal, options);
  } catch (const std::exception & error) {
    RCLCPP_ERROR(get_logger(), "ExecuteWorkflow submission failed: %s", error.what());
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->finish_locked(2);
    return false;
  }
  return true;
}

bool PerceptionTaskAdapterNode::process_image_message(
  const sensor_msgs::msg::Image & message, std::int64_t now_ns)
{
  const std::int64_t stamp_ns = rclcpp::Time(message.header.stamp).nanoseconds();
  const std::int64_t max_age_ns = impl_->max_image_age_ms * 1000000;
  const std::int64_t max_future_skew_ns = impl_->max_image_future_skew_ms * 1000000;
  if (frame_is_stale(stamp_ns, now_ns, max_age_ns, max_future_skew_ns)) {
    RCLCPP_WARN_THROTTLE(
      get_logger(), *get_clock(), 1000,
      "Refusing image: header timestamp is missing, stale, or in the future "
      "(age=%.1f ms, limit=%lld ms)",
      static_cast<double>(now_ns - stamp_ns) / 1000000.0,
      static_cast<long long>(impl_->max_image_age_ms));
    return false;
  }

  cv::Mat frame;
  try {
    frame = image_to_mat(message);
  } catch (const std::invalid_argument & error) {
    RCLCPP_ERROR(get_logger(), "Refusing image: %s", error.what());
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->stop_locked(2);
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->require_calibration && !impl_->calibration.valid()) {
      RCLCPP_WARN_THROTTLE(
        get_logger(), *get_clock(), 1000,
        "Refusing image until camera calibration arrives on %s",
        impl_->camera_info_topic.c_str());
      return false;
    }
  }
  return process_frame(frame, false, stamp_ns);
}

void PerceptionTaskAdapterNode::set_camera_calibration(
  const CameraCalibration & calibration)
{
  if (!calibration.valid()) {
    RCLCPP_WARN(get_logger(), "Ignoring invalid camera calibration");
    return;
  }
  std::lock_guard<std::mutex> lock(impl_->mutex);
  const bool first = !impl_->calibration.valid();
  impl_->calibration = calibration;
  impl_->invalid_calibration_reported = false;
  if (first) {
    RCLCPP_INFO(
      get_logger(), "Camera calibration installed (fx=%.1f fy=%.1f cx=%.1f cy=%.1f)",
      calibration.camera_matrix.at<double>(0, 0),
      calibration.camera_matrix.at<double>(1, 1),
      calibration.camera_matrix.at<double>(0, 2),
      calibration.camera_matrix.at<double>(1, 2));
  }
}

void PerceptionTaskAdapterNode::update_calibration_from_message(
  const sensor_msgs::msg::CameraInfo & message)
{
  const CameraCalibration parsed = calibration_from_camera_info(message);
  if (!parsed.valid()) {
    RCLCPP_WARN(get_logger(), "Ignoring invalid CameraInfo calibration");
    return;
  }
  set_camera_calibration(parsed);
}

int PerceptionTaskAdapterNode::run_image()
{
  cv::Mat image;
  try {
    image = cv::imread(impl_->image_path, cv::IMREAD_COLOR);
  } catch (const cv::Exception & error) {
    RCLCPP_ERROR(
      get_logger(), "Unable to read image %s: %s", impl_->image_path.c_str(),
      error.what());
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->stop_locked(2);
    return 2;
  }
  if (image.empty()) {
    RCLCPP_ERROR(get_logger(), "Unable to read image: %s", impl_->image_path.c_str());
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->stop_locked(2);
    return 2;
  }
  if (!process_frame(image, true)) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->finished) {
      impl_->stop_locked(2);
    }
    return impl_->exit_code;
  }
  return 0;
}

int PerceptionTaskAdapterNode::run_camera()
{
  cv::VideoCapture camera;
  try {
    camera.open(impl_->camera_index);
  } catch (const cv::Exception & error) {
    RCLCPP_ERROR(
      get_logger(), "Unable to open camera index %d: %s", impl_->camera_index, error.what());
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->stop_locked(2);
    return 2;
  }
  if (!camera.isOpened()) {
    RCLCPP_ERROR(get_logger(), "Unable to open camera index %d", impl_->camera_index);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->stop_locked(2);
    return 2;
  }

  int consecutive_failures = 0;
  while (rclcpp::ok() && !finished()) {
    rclcpp::spin_some(shared_from_this());
    cv::Mat frame;
    bool read_ok = false;
    try {
      read_ok = camera.read(frame);
    } catch (const cv::Exception & error) {
      RCLCPP_ERROR(get_logger(), "Camera read failed: %s", error.what());
      std::lock_guard<std::mutex> lock(impl_->mutex);
      impl_->stop_locked(2);
      return 2;
    }
    if (!read_ok) {
      ++consecutive_failures;
      if (consecutive_failures >= 5) {
        RCLCPP_ERROR(get_logger(), "Camera read failed five consecutive times");
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->stop_locked(2);
        return 2;
      }
      continue;
    }
    consecutive_failures = 0;
    try {
      process_frame(frame, false);
    } catch (const cv::Exception & error) {
      RCLCPP_ERROR(get_logger(), "Camera frame processing failed: %s", error.what());
    }
  }
  return exit_code();
}

int PerceptionTaskAdapterNode::run_topic()
{
  while (rclcpp::ok() && !finished()) {
    rclcpp::spin_some(shared_from_this());
    sensor_msgs::msg::Image::ConstSharedPtr pending;
    {
      std::lock_guard<std::mutex> lock(impl_->frame_mutex);
      pending = impl_->pending_image;
      impl_->pending_image.reset();
    }
    if (pending) {
      try {
        process_image_message(*pending, now().nanoseconds());
      } catch (const cv::Exception & error) {
        RCLCPP_ERROR(get_logger(), "Topic frame processing failed: %s", error.what());
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return exit_code();
}

void PerceptionTaskAdapterNode::cancel_active()
{
  using namespace std::chrono_literals;
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  GoalHandle::SharedPtr handle;
  while (std::chrono::steady_clock::now() < deadline && rclcpp::ok()) {
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      // A missing handle means there is nothing to cancel, not that the input
      // loop stopped: an accepted workflow keeps its handle until it finishes.
      handle = impl_->goal_handle;
    }
    if (handle) {
      break;
    }
    // Another thread may already own this node's wait set; spinning here would
    // then throw. Waiting for the handle is what this loop actually needs.
    try {
      rclcpp::spin_some(shared_from_this());
    } catch (const std::runtime_error &) {
    }
    std::this_thread::sleep_for(10ms);
  }
  if (!handle) {
    RCLCPP_WARN(get_logger(), "No GoalHandle available before shutdown deadline");
    return;
  }
  auto future = impl_->action_client->async_cancel_goal(handle);
  const auto remaining = deadline - std::chrono::steady_clock::now();
  if (remaining > std::chrono::steady_clock::duration::zero()) {
    try {
      rclcpp::spin_until_future_complete(shared_from_this(), future, remaining);
    } catch (const std::runtime_error &) {
    }
  }
}

void PerceptionTaskAdapterNode::stop()
{
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->stop_locked(0);
}

bool PerceptionTaskAdapterNode::finished() const
{
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->finished;
}

int PerceptionTaskAdapterNode::exit_code() const
{
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->exit_code;
}

std::optional<MarkerPose> PerceptionTaskAdapterNode::last_trigger_pose() const
{
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->last_event_pose;
}

}  // namespace perception_task_adapter
