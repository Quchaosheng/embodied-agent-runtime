#include "perception_task_adapter/perception_task_adapter_node.hpp"

#include "perception_task_adapter/image_input.hpp"
#include "robot_task_interfaces/action/execute_workflow.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <opencv2/aruco.hpp>
#include <opencv2/imgcodecs.hpp>
#include <rclcpp/rclcpp.hpp>
#include <rclcpp_action/rclcpp_action.hpp>
#include <sensor_msgs/msg/camera_info.hpp>
#include <sensor_msgs/msg/image.hpp>

#include "marker_test_utils.hpp"

namespace
{

using namespace std::chrono_literals;
using ExecuteWorkflow = robot_task_interfaces::action::ExecuteWorkflow;
using ServerGoalHandle = rclcpp_action::ServerGoalHandle<ExecuteWorkflow>;

cv::Mat marker_image(int marker_id)
{
  const auto dictionary = cv::aruco::getPredefinedDictionary(cv::aruco::DICT_4X4_50);
  cv::Mat marker;
  cv::aruco::drawMarker(dictionary, marker_id, 300, marker);
  cv::Mat canvas(400, 400, CV_8UC1, cv::Scalar(255));
  marker.copyTo(canvas(cv::Rect(50, 50, marker.cols, marker.rows)));
  return canvas;
}

cv::Mat ambiguous_image()
{
  cv::Mat image(500, 900, CV_8UC1, cv::Scalar(255));
  const auto ten = marker_image(10)(cv::Rect(50, 50, 300, 300));
  const auto twenty = marker_image(20)(cv::Rect(50, 50, 300, 300));
  ten.copyTo(image(cv::Rect(75, 100, 300, 300)));
  twenty.copyTo(image(cv::Rect(525, 100, 300, 300)));
  return image;
}

class FakeWorkflowServer : public rclcpp::Node
{
public:
  FakeWorkflowServer()
  : Node("perception_fake_workflow_server")
  {
    server_ = rclcpp_action::create_server<ExecuteWorkflow>(
      this, "execute_workflow",
      [this](const rclcpp_action::GoalUUID &, const std::shared_ptr<const ExecuteWorkflow::Goal>) {
        if (accept_) {
          return rclcpp_action::GoalResponse::ACCEPT_AND_EXECUTE;
        }
        return rclcpp_action::GoalResponse::REJECT;
      },
      [this](const std::shared_ptr<ServerGoalHandle>) {
        {
          const std::lock_guard<std::mutex> lock(mutex_);
          ++cancel_count_;
        }
        changed_.notify_all();
        return rclcpp_action::CancelResponse::ACCEPT;
      },
      [this](const std::shared_ptr<ServerGoalHandle> handle) {
        {
          const std::lock_guard<std::mutex> lock(mutex_);
          handles_.push_back(handle);
        }
        changed_.notify_all();
      });
  }

  bool wait_for_goals(std::size_t count)
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, 2s, [this, count]() {return handles_.size() >= count;});
  }

  ExecuteWorkflow::Goal goal(std::size_t index) const
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    return *handles_.at(index)->get_goal();
  }

  std::size_t goal_count() const
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    return handles_.size();
  }

  std::size_t cancel_count() const
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    return cancel_count_;
  }

  bool wait_for_cancel(
    const std::chrono::milliseconds timeout = 2s, const std::size_t count = 1)
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, timeout, [this, count]() {return cancel_count_ >= count;});
  }

  void complete(std::size_t index)
  {
    std::shared_ptr<ServerGoalHandle> handle;
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      handle = handles_.at(index);
    }
    auto result = std::make_shared<ExecuteWorkflow::Result>();
    result->outcome = ExecuteWorkflow::Result::COMPLETED;
    result->message = "done";
    handle->succeed(result);
  }

  void reject_goals(bool reject) {accept_ = !reject;}

private:
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<std::shared_ptr<ServerGoalHandle>> handles_;
  std::size_t cancel_count_{0};
  bool accept_{true};
  rclcpp_action::Server<ExecuteWorkflow>::SharedPtr server_;
};

class ActionSubmissionTest : public testing::Test
{
protected:
  static void SetUpTestSuite()
  {
    int argc = 1;
    char name[] = "test_action_submission";
    char * argv[] = {name, nullptr};
    rclcpp::init(argc, argv);
  }

  static void TearDownTestSuite() {rclcpp::shutdown();}

  void SetUp() override
  {
    rclcpp::NodeOptions options;
    options.parameter_overrides(
      {
        rclcpp::Parameter("input_mode", "camera"),
        rclcpp::Parameter("confirm_frames", 3),
        rclcpp::Parameter("rearm_missing_frames", 5),
        // No such device, so a failure-path test cannot depend on a real camera
        // being present or absent on the machine running it.
        rclcpp::Parameter("camera_index", kUnavailableCameraIndex),
      });
    adapter_ = std::make_shared<perception_task_adapter::PerceptionTaskAdapterNode>(options);
    server_ = std::make_shared<FakeWorkflowServer>();
    executor_.add_node(adapter_);
    executor_.add_node(server_);
    spin_thread_ = std::thread([this]() {executor_.spin();});
  }

  void TearDown() override
  {
    executor_.cancel();
    spin_thread_.join();
    executor_.remove_node(adapter_);
    executor_.remove_node(server_);
    adapter_.reset();
    server_.reset();
  }

  static constexpr std::int64_t kUnavailableCameraIndex = 4096;

  std::shared_ptr<perception_task_adapter::PerceptionTaskAdapterNode> adapter_;
  std::shared_ptr<FakeWorkflowServer> server_;
  rclcpp::executors::MultiThreadedExecutor executor_;
  std::thread spin_thread_;
};

TEST_F(ActionSubmissionTest, SubmitsExactWorkflowAndSuppressesDuplicates)
{
  ASSERT_TRUE(adapter_->process_frame(marker_image(10), true));
  ASSERT_TRUE(server_->wait_for_goals(1));
  const auto first = server_->goal(0);
  EXPECT_EQ(first.workflow_id, "single_task");
  EXPECT_EQ(first.target_id, "dock_a");
  EXPECT_FALSE(first.request_id.empty());
  EXPECT_EQ(first.task_id, first.request_id);
  EXPECT_EQ(first.allowed_duration.sec, 3);
  EXPECT_EQ(first.allowed_duration.nanosec, 0U);
  EXPECT_FALSE(adapter_->process_frame(marker_image(10), true));
  EXPECT_EQ(server_->goal_count(), 1U);

  server_->complete(0);
  for (int frame = 0; frame < 100; ++frame) {
    EXPECT_FALSE(adapter_->process_frame(cv::Mat{}, false));
    std::this_thread::sleep_for(5ms);
  }
  ASSERT_TRUE(adapter_->process_frame(marker_image(10), true));
  ASSERT_TRUE(server_->wait_for_goals(2));
  EXPECT_NE(server_->goal(1).request_id, first.request_id);
}

TEST_F(ActionSubmissionTest, RejectsAmbiguousImage)
{
  EXPECT_FALSE(adapter_->process_frame(ambiguous_image(), true));
  EXPECT_EQ(server_->goal_count(), 0U);
}

TEST_F(ActionSubmissionTest, HandlesRejectedGoalWithoutRetry)
{
  server_->reject_goals(true);
  EXPECT_TRUE(adapter_->process_frame(marker_image(20), true));
  for (int attempt = 0; attempt < 20 && server_->goal_count() == 0; ++attempt) {
    std::this_thread::sleep_for(5ms);
  }
  EXPECT_EQ(server_->goal_count(), 0U);
  EXPECT_FALSE(adapter_->process_frame(marker_image(20), true));
}

TEST_F(ActionSubmissionTest, CameraFramesConfirmSuppressAndRearm)
{
  EXPECT_FALSE(adapter_->process_frame(marker_image(20), false));
  EXPECT_FALSE(adapter_->process_frame(marker_image(20), false));
  ASSERT_TRUE(adapter_->process_frame(marker_image(20), false));
  ASSERT_TRUE(server_->wait_for_goals(1));
  EXPECT_EQ(server_->goal(0).workflow_id, "ready_then_task");
  EXPECT_EQ(server_->goal(0).target_id, "home");

  for (int frame = 0; frame < 10; ++frame) {
    EXPECT_FALSE(adapter_->process_frame(marker_image(20), false));
  }
  EXPECT_EQ(server_->goal_count(), 1U);

  server_->complete(0);
  for (int frame = 0; frame < 100; ++frame) {
    EXPECT_FALSE(adapter_->process_frame(cv::Mat{}, false));
    std::this_thread::sleep_for(5ms);
  }
  EXPECT_FALSE(adapter_->process_frame(marker_image(20), false));
  EXPECT_FALSE(adapter_->process_frame(marker_image(20), false));
  ASSERT_TRUE(adapter_->process_frame(marker_image(20), false));
  ASSERT_TRUE(server_->wait_for_goals(2));
}

// A camera failure stops the input loop, but a workflow that was already
// accepted must still be cancelled on the way out; otherwise the adapter exits
// while the orchestrator keeps running the workflow.
TEST_F(ActionSubmissionTest, CameraFailureStillCancelsAcceptedWorkflow)
{
  ASSERT_TRUE(adapter_->process_frame(marker_image(10), true));
  ASSERT_TRUE(server_->wait_for_goals(1));
  EXPECT_EQ(server_->cancel_count(), 0U);

  // Same sequence the binary runs on a camera fault: run_camera() reports the
  // failure, then main() cancels whatever workflow is still accepted.
  const int run_code = adapter_->run_camera();
  EXPECT_EQ(run_code, 2);

  // In production the workflow server is a separate process, so the adapter
  // never spins it. Hand the adapter node to cancel_active() alone and let the
  // executor keep serving the fake server.
  executor_.remove_node(adapter_);
  adapter_->cancel_active();
  executor_.add_node(adapter_);

  EXPECT_TRUE(server_->wait_for_cancel(3s));
  EXPECT_EQ(server_->cancel_count(), 1U);
}

// While a workflow runs, detection results are discarded anyway. Skipping the
// detection is not observable from outside (the trigger resets its state in
// both paths), so this pins the behaviour that must not change: frames are
// still consumed, no second goal is submitted, and the adapter stays healthy.
TEST_F(ActionSubmissionTest, ActiveWorkflowConsumesFramesWithoutRearming)
{
  ASSERT_TRUE(adapter_->process_frame(marker_image(10), true));
  ASSERT_TRUE(server_->wait_for_goals(1));

  for (int frame = 0; frame < 5; ++frame) {
    EXPECT_FALSE(adapter_->process_frame(cv::Mat{}, false));
    EXPECT_FALSE(adapter_->process_frame(marker_image(20), false));
  }
  EXPECT_EQ(server_->goal_count(), 1U);
  EXPECT_FALSE(adapter_->finished());

  // After the workflow ends the adapter re-arms: a different marker confirms
  // again and submits a second workflow. (Camera mode never sets `finished`;
  // only image mode exits on its own.)
  server_->complete(0);
  // Wait for the result callback to clear the active workflow before re-arming.
  for (int frame = 0; frame < 100; ++frame) {
    adapter_->process_frame(cv::Mat{}, false);
    std::this_thread::sleep_for(5ms);
  }
  EXPECT_FALSE(adapter_->process_frame(marker_image(20), false));
  EXPECT_FALSE(adapter_->process_frame(marker_image(20), false));
  ASSERT_TRUE(adapter_->process_frame(marker_image(20), false));
  ASSERT_TRUE(server_->wait_for_goals(2));
  EXPECT_EQ(server_->goal(1).target_id, "home");
}

TEST_F(ActionSubmissionTest, AmbiguousCameraFrameResetsConfirmation)
{
  EXPECT_FALSE(adapter_->process_frame(marker_image(10), false));
  EXPECT_FALSE(adapter_->process_frame(marker_image(10), false));
  EXPECT_FALSE(adapter_->process_frame(ambiguous_image(), false));
  EXPECT_FALSE(adapter_->process_frame(marker_image(10), false));
  EXPECT_FALSE(adapter_->process_frame(marker_image(10), false));
  ASSERT_TRUE(adapter_->process_frame(marker_image(10), false));
  ASSERT_TRUE(server_->wait_for_goals(1));
}

class ImageModeTest : public testing::Test
{
protected:
  static void SetUpTestSuite()
  {
    int argc = 1;
    char name[] = "test_image_mode";
    char * argv[] = {name, nullptr};
    rclcpp::init(argc, argv);
  }

  static void TearDownTestSuite() {rclcpp::shutdown();}

  void SetUp() override
  {
    image_path_ = std::filesystem::temp_directory_path() /
      ("perception_aruco_" + std::to_string(counter_++) + ".png");
    ASSERT_TRUE(cv::imwrite(image_path_.string(), marker_image(10)));
    rclcpp::NodeOptions options;
    options.parameter_overrides(
      {
        rclcpp::Parameter("input_mode", "image"),
        rclcpp::Parameter("image_path", image_path_.string()),
      });
    adapter_ = std::make_shared<perception_task_adapter::PerceptionTaskAdapterNode>(options);
    server_ = std::make_shared<FakeWorkflowServer>();
    executor_.add_node(adapter_);
    executor_.add_node(server_);
    spin_thread_ = std::thread([this]() {executor_.spin();});
  }

  void TearDown() override
  {
    executor_.cancel();
    spin_thread_.join();
    executor_.remove_node(adapter_);
    executor_.remove_node(server_);
    adapter_.reset();
    server_.reset();
    std::filesystem::remove(image_path_);
  }

  static inline unsigned counter_{};
  std::filesystem::path image_path_;
  std::shared_ptr<perception_task_adapter::PerceptionTaskAdapterNode> adapter_;
  std::shared_ptr<FakeWorkflowServer> server_;
  rclcpp::executors::MultiThreadedExecutor executor_;
  std::thread spin_thread_;
};

TEST_F(ImageModeTest, GeneratedPngSubmitsOneWorkflowAndCompletes)
{
  EXPECT_EQ(adapter_->run_image(), 0);
  ASSERT_TRUE(server_->wait_for_goals(1));
  const auto goal = server_->goal(0);
  EXPECT_EQ(goal.workflow_id, "single_task");
  EXPECT_EQ(goal.target_id, "dock_a");
  server_->complete(0);
  for (int attempt = 0; attempt < 100 && !adapter_->finished(); ++attempt) {
    std::this_thread::sleep_for(5ms);
  }
  EXPECT_TRUE(adapter_->finished());
  EXPECT_EQ(adapter_->exit_code(), 0);
  EXPECT_EQ(server_->goal_count(), 1U);
}


class PoseGateTest : public testing::Test
{
protected:
  static void SetUpTestSuite()
  {
    int argc = 1;
    char name[] = "test_pose_gate";
    char * argv[] = {name, nullptr};
    rclcpp::init(argc, argv);
  }

  static void TearDownTestSuite() {rclcpp::shutdown();}

  void SetUp() override
  {
    rclcpp::NodeOptions options;
    options.parameter_overrides(
      {
        rclcpp::Parameter("input_mode", "camera"),
        rclcpp::Parameter("camera_index", 4096),
        rclcpp::Parameter("max_marker_distance_m", 0.5),
        rclcpp::Parameter("min_marker_distance_m", 0.05),
        rclcpp::Parameter("max_marker_tilt_deg", 60.0),
        rclcpp::Parameter("marker_size_m", 0.12),
      });
    adapter_ = std::make_shared<perception_task_adapter::PerceptionTaskAdapterNode>(options);
    perception_task_adapter::CameraCalibration calibration;
    calibration.camera_matrix = cv::Mat(kCameraMatrix).clone();
    calibration.distortion_coefficients = cv::Mat::zeros(1, 5, CV_64FC1);
    adapter_->set_camera_calibration(calibration);
    server_ = std::make_shared<FakeWorkflowServer>();
    executor_.add_node(adapter_);
    executor_.add_node(server_);
    spin_thread_ = std::thread([this]() {executor_.spin();});
  }

  void TearDown() override
  {
    executor_.cancel();
    spin_thread_.join();
    executor_.remove_node(adapter_);
    executor_.remove_node(server_);
    adapter_.reset();
    server_.reset();
  }

  static inline const cv::Matx33d kCameraMatrix =
    perception_test::pinhole(700.0, 700.0, 400.0, 300.0);

  std::shared_ptr<perception_task_adapter::PerceptionTaskAdapterNode> adapter_;
  std::shared_ptr<FakeWorkflowServer> server_;
  rclcpp::executors::MultiThreadedExecutor executor_;
  std::thread spin_thread_;
};

TEST_F(PoseGateTest, UnreachableMarkerIsSeenButDoesNotTrigger)
{
  // Detectable at 0.8 m, but the configured gate ends at 0.5 m: visibility is
  // not reachability.
  const cv::Mat far = perception_test::projected_marker_image(
    10, kCameraMatrix, cv::Vec3d(0.0, 0.0, 0.0), cv::Vec3d(0.0, 0.0, 0.8), 0.12);
  EXPECT_FALSE(adapter_->process_frame(far, true));
  EXPECT_EQ(server_->goal_count(), 0U);
  EXPECT_FALSE(adapter_->last_trigger_pose().has_value());
}

TEST_F(PoseGateTest, ReachableMarkerCarriesItsPoseAndHeaderTimestamp)
{
  const cv::Mat near = perception_test::projected_marker_image(
    10, kCameraMatrix, cv::Vec3d(M_PI - 0.25, 0.0, 0.0),
    cv::Vec3d(0.03, 0.0, 0.3), 0.12);
  constexpr std::int64_t kStampNs = 1'700'000'000'000'000'000LL;
  ASSERT_TRUE(adapter_->process_frame(near, true, kStampNs));
  ASSERT_TRUE(server_->wait_for_goals(1));
  // The image header timestamp, not wall time, names the request.
  EXPECT_EQ(server_->goal(0).request_id, "aruco-10-1700000000000-1");
  EXPECT_EQ(server_->goal(0).target_id, "dock_a");

  const auto pose = adapter_->last_trigger_pose();
  ASSERT_TRUE(pose.has_value()) << "trigger must carry the estimated pose";
  EXPECT_NEAR(pose->distance_m, 0.3, 0.06);
  EXPECT_NEAR(pose->tilt_rad, 0.25, 0.2);
  EXPECT_TRUE(std::isfinite(pose->yaw_rad));
}

class TopicPublisher : public rclcpp::Node
{
public:
  TopicPublisher(const std::string & image_topic, const std::string & camera_info_topic)
  : Node("perception_test_image_publisher")
  {
    image_publisher_ = create_publisher<sensor_msgs::msg::Image>(image_topic, 10);
    camera_info_publisher_ =
      create_publisher<sensor_msgs::msg::CameraInfo>(camera_info_topic, 10);
  }

  bool wait_for_subscribers(std::chrono::milliseconds timeout)
  {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      if (image_publisher_->get_subscription_count() > 0 &&
        camera_info_publisher_->get_subscription_count() > 0)
      {
        return true;
      }
      std::this_thread::sleep_for(10ms);
    }
    return false;
  }

  void publish_camera_info(const sensor_msgs::msg::CameraInfo & info)
  {
    camera_info_publisher_->publish(info);
  }

  void publish_image(const cv::Mat & image, std::int64_t stamp_ns)
  {
    sensor_msgs::msg::Image message;
    const std::int64_t seconds = stamp_ns / 1'000'000'000LL;
    const std::int64_t nanoseconds = stamp_ns % 1'000'000'000LL;
    message.header.stamp.sec = static_cast<std::int32_t>(seconds);
    message.header.stamp.nanosec = static_cast<std::uint32_t>(nanoseconds);
    message.height = static_cast<std::uint32_t>(image.rows);
    message.width = static_cast<std::uint32_t>(image.cols);
    message.encoding = "mono8";
    message.step = static_cast<std::uint32_t>(image.cols);
    message.data.assign(image.data, image.data + image.total());
    image_publisher_->publish(message);
  }

private:
  rclcpp::Publisher<sensor_msgs::msg::Image>::SharedPtr image_publisher_;
  rclcpp::Publisher<sensor_msgs::msg::CameraInfo>::SharedPtr camera_info_publisher_;
};

class TopicInputTest : public testing::Test
{
protected:
  static void SetUpTestSuite()
  {
    int argc = 1;
    char name[] = "test_topic_input";
    char * argv[] = {name, nullptr};
    rclcpp::init(argc, argv);
  }

  static void TearDownTestSuite() {rclcpp::shutdown();}

  void SetUp() override
  {
    rclcpp::NodeOptions options;
    options.parameter_overrides(
      {
        rclcpp::Parameter("input_mode", "topic"),
        rclcpp::Parameter("image_topic", "test_image_raw"),
        rclcpp::Parameter("camera_info_topic", "test_camera_info"),
        rclcpp::Parameter("require_calibration", true),
        rclcpp::Parameter("confirm_frames", 3),
        rclcpp::Parameter("rearm_missing_frames", 2),
        rclcpp::Parameter("max_marker_distance_m", 0.5),
        rclcpp::Parameter("max_image_age_ms", 1500),
        rclcpp::Parameter("marker_size_m", 0.12),
      });
    adapter_ = std::make_shared<perception_task_adapter::PerceptionTaskAdapterNode>(options);
    server_ = std::make_shared<FakeWorkflowServer>();
    publisher_ = std::make_shared<TopicPublisher>("test_image_raw", "test_camera_info");
    executor_.add_node(server_);
    executor_.add_node(publisher_);
    spin_thread_ = std::thread([this]() {executor_.spin();});
    run_thread_ = std::thread([this]() {run_code_ = adapter_->run_topic();});
  }

  void TearDown() override
  {
    adapter_->stop();
    if (run_thread_.joinable()) {
      run_thread_.join();
    }
    executor_.cancel();
    spin_thread_.join();
    executor_.remove_node(server_);
    executor_.remove_node(publisher_);
    adapter_.reset();
    server_.reset();
    publisher_.reset();
  }

  sensor_msgs::msg::CameraInfo camera_info() const
  {
    sensor_msgs::msg::CameraInfo info;
    info.width = 800;
    info.height = 600;
    info.k = {700.0, 0.0, 400.0, 0.0, 700.0, 300.0, 0.0, 0.0, 1.0};
    return info;
  }

  std::shared_ptr<perception_task_adapter::PerceptionTaskAdapterNode> adapter_;
  std::shared_ptr<FakeWorkflowServer> server_;
  std::shared_ptr<TopicPublisher> publisher_;
  rclcpp::executors::MultiThreadedExecutor executor_;
  std::thread spin_thread_;
  std::thread run_thread_;
  int run_code_{5};
};

TEST_F(TopicInputTest, RefusesStaleAndUnreachableImagesThenSubmitsFreshReachableFrame)
{
  ASSERT_TRUE(publisher_->wait_for_subscribers(std::chrono::milliseconds(5000)));
  for (int attempt = 0; attempt < 5; ++attempt) {
    publisher_->publish_camera_info(camera_info());
    std::this_thread::sleep_for(20ms);
  }
  std::this_thread::sleep_for(200ms);

  const auto current_time = []() {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    };
  const auto now_ns = current_time();
  const cv::Mat reachable = perception_test::projected_marker_image(
    10, perception_test::pinhole(700.0, 700.0, 400.0, 300.0),
    cv::Vec3d(M_PI - 0.2, 0.0, 0.0), cv::Vec3d(0.0, 0.0, 0.3), 0.12);
  const cv::Mat unreachable = perception_test::projected_marker_image(
    10, perception_test::pinhole(700.0, 700.0, 400.0, 300.0),
    cv::Vec3d(M_PI, 0.0, 0.0), cv::Vec3d(0.0, 0.0, 0.8), 0.12);

  // A stale header timestamp must be refused even though the marker is
  // reachable and readable.
  for (int frame = 0; frame < 4; ++frame) {
    publisher_->publish_image(reachable, now_ns - 10'000'000'000LL);
    std::this_thread::sleep_for(40ms);
  }
  std::this_thread::sleep_for(300ms);
  EXPECT_EQ(server_->goal_count(), 0U);

  // Fresh frames of an out-of-reach marker are detected but gated.
  const std::int64_t unreachable_now_ns = current_time();
  for (int frame = 0; frame < 4; ++frame) {
    publisher_->publish_image(unreachable, unreachable_now_ns - 20'000'000LL);
    std::this_thread::sleep_for(40ms);
  }
  std::this_thread::sleep_for(300ms);
  EXPECT_EQ(server_->goal_count(), 0U);

  // Reachable, fresh frames confirm and submit. The same header stamp is used
  // for every frame so the request identity is deterministic.
  const std::int64_t stamp_ns = current_time() - 20'000'000LL;
  const auto expected_timestamp_ms = static_cast<std::int64_t>(stamp_ns / 1'000'000LL);
  for (int frame = 0; frame < 20 && server_->goal_count() == 0U; ++frame) {
    publisher_->publish_image(reachable, stamp_ns);
    std::this_thread::sleep_for(50ms);
  }
  ASSERT_TRUE(server_->wait_for_goals(1));
  const auto goal = server_->goal(0);
  EXPECT_EQ(goal.workflow_id, "single_task");
  EXPECT_EQ(goal.target_id, "dock_a");
  EXPECT_EQ(
    goal.request_id,
    "aruco-10-" + std::to_string(expected_timestamp_ms) + "-1");

  const auto pose = adapter_->last_trigger_pose();
  ASSERT_TRUE(pose.has_value());
  EXPECT_NEAR(pose->distance_m, 0.3, 0.06);
  EXPECT_NEAR(pose->tilt_rad, 0.2, 0.2);

  server_->complete(0);
  for (int attempt = 0; attempt < 100; ++attempt) {
    if (!adapter_->finished()) {
      std::this_thread::sleep_for(10ms);
    }
  }
  adapter_->stop();
  run_thread_.join();
  EXPECT_EQ(run_code_, 0);
  EXPECT_EQ(server_->goal_count(), 1U);
}

}  // namespace
