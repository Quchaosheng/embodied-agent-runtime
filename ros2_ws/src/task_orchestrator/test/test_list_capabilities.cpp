#include "task_orchestrator_node.hpp"

#include "robot_task_interfaces/srv/list_capabilities.hpp"
#include "runtime_capabilities/manifest.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <rclcpp/rclcpp.hpp>
#include <rclcpp/executors/multi_threaded_executor.hpp>

namespace
{

using namespace std::chrono_literals;
using ListCapabilities = robot_task_interfaces::srv::ListCapabilities;

class ListCapabilitiesTest : public ::testing::Test
{
protected:
  static void SetUpTestSuite()
  {
    int argc = 1;
    char name[] = "test_list_capabilities";
    char * argv[] = {name, nullptr};
    rclcpp::init(argc, argv);
  }

  static void TearDownTestSuite() {rclcpp::shutdown();}

  // Returns the service reply from /task_orchestrator/list_capabilities.
  static ListCapabilities::Response call(const std::shared_ptr<rclcpp::Node> & node)
  {
    auto client_node = std::make_shared<rclcpp::Node>("list_capabilities_client");
    auto client = client_node->create_client<ListCapabilities>(
      "/task_orchestrator/list_capabilities");
    rclcpp::executors::MultiThreadedExecutor executor;
    executor.add_node(node);
    executor.add_node(client_node);
    std::thread spin([&executor]() {executor.spin();});
    ListCapabilities::Response response;
    try {
      if (!client->wait_for_service(5s)) {
        ADD_FAILURE() << "list_capabilities service never appeared";
      } else {
        auto request = std::make_shared<ListCapabilities::Request>();
        auto future = client->async_send_request(request);
        if (future.wait_for(5s) != std::future_status::ready) {
          ADD_FAILURE() << "list_capabilities did not answer";
        } else {
          response = *future.get();
        }
      }
    } catch (...) {
      executor.cancel();
      if (spin.joinable()) {
        spin.join();
      }
      throw;
    }
    executor.cancel();
    if (spin.joinable()) {
      spin.join();
    }
    return response;
  }
};

// The shipped manifest is what the runtime enforces; the ROS service must
// report exactly what the loader sees, not a hand-written copy.
TEST_F(ListCapabilitiesTest, ReportsTheShippedManifest)
{
  auto options = rclcpp::NodeOptions().parameter_overrides({
      rclcpp::Parameter("capabilities_file", CAPABILITIES_CONFIG)});
  auto node = task_orchestrator::make_task_orchestrator_node(options);
  const auto response = call(node);

  const auto manifest = runtime_capabilities::Manifest::load(CAPABILITIES_CONFIG);
  EXPECT_TRUE(response.available);
  EXPECT_EQ(response.source_path, CAPABILITIES_CONFIG);
  ASSERT_EQ(response.workflow_ids.size(), manifest.workflows().size());
  for (std::size_t index = 0; index < response.workflow_ids.size(); ++index) {
    EXPECT_EQ(response.workflow_ids[index], manifest.workflows()[index].id);
    ASSERT_LT(index, response.workflow_requires_ready.size());
    EXPECT_EQ(
      response.workflow_requires_ready[index],
      manifest.workflows()[index].requires_ready);
  }
  ASSERT_EQ(response.target_ids.size(), manifest.target_ids().size());
  ASSERT_EQ(response.target_arguments.size(), manifest.target_ids().size());
  for (std::size_t index = 0; index < response.target_ids.size(); ++index) {
    EXPECT_EQ(response.target_ids[index], manifest.target_ids()[index]);
    EXPECT_EQ(
      response.target_arguments[index],
      *manifest.target_argument(manifest.target_ids()[index]));
  }
  ASSERT_EQ(response.command_opcodes.size(), manifest.commands().size());
  ASSERT_EQ(response.command_names.size(), manifest.commands().size());
  ASSERT_EQ(response.command_argument_counts.size(), manifest.commands().size());
  ASSERT_EQ(response.command_max_duration_ms.size(), manifest.commands().size());
  std::size_t argument_offset = 0;
  for (std::size_t index = 0; index < response.command_opcodes.size(); ++index) {
    const auto & expected = manifest.commands()[index];
    EXPECT_EQ(response.command_opcodes[index], expected.opcode);
    EXPECT_EQ(response.command_names[index], expected.name);
    EXPECT_EQ(
      response.command_max_duration_ms[index],
      static_cast<std::uint64_t>(expected.max_duration_ms));
    ASSERT_EQ(response.command_argument_counts[index], expected.arguments.size());
    for (const auto argument : expected.arguments) {
      ASSERT_LT(argument_offset, response.command_arguments.size());
      EXPECT_EQ(response.command_arguments[argument_offset], argument);
      ++argument_offset;
    }
  }
  EXPECT_EQ(argument_offset, response.command_arguments.size());
  EXPECT_EQ(
    response.max_duration_ms,
    static_cast<std::uint64_t>(manifest.limits().max_duration_ms));
  EXPECT_EQ(response.max_steps, static_cast<std::uint64_t>(manifest.limits().max_steps));
}

// Without a manifest the node still reports the built-in allowlist it actually
// enforces, and marks it unavailable instead of pretending it is the manifest.
TEST_F(ListCapabilitiesTest, ReportsBuiltInAllowlistWithoutAManifest)
{
  auto node = task_orchestrator::make_task_orchestrator_node();
  const auto response = call(node);
  EXPECT_FALSE(response.available);
  EXPECT_TRUE(response.source_path.empty());
  ASSERT_EQ(response.workflow_ids.size(), 2U);
  EXPECT_EQ(response.workflow_ids[0], "single_task");
  EXPECT_EQ(response.workflow_ids[1], "ready_then_task");
  EXPECT_TRUE(response.target_ids.empty());
  EXPECT_TRUE(response.command_opcodes.empty());
}

}  // namespace
