#include "device_bridge/device_bridge_node.hpp"

#include <chrono>
#include <csignal>
#include <memory>

#include <rclcpp/rclcpp.hpp>

namespace
{

volatile std::sig_atomic_t stop_requested{};

void request_stop(int) {stop_requested = 1;}

}  // namespace

int main(int argc, char ** argv)
{
  // The default handler shuts the context down at once. A worker that is
  // mid-command then cannot report the STOP it still has to send, and the
  // exception from its next publish used to abort the process.
  rclcpp::init(
    argc, argv, rclcpp::InitOptions{}, rclcpp::SignalHandlerOptions::None);
  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);
  try {
    const auto node = std::make_shared<DeviceBridgeNode>();
    rclcpp::executors::SingleThreadedExecutor executor;
    executor.add_node(node);
    while (stop_requested == 0 && rclcpp::ok()) {
      executor.spin_once(std::chrono::milliseconds(20));
    }
    // Keep serving until the worker has stopped the device and reported the
    // result. The wait is bounded by the worker's own stop deadline.
    node->request_shutdown();
    while (!node->shutdown_complete() && rclcpp::ok()) {
      executor.spin_once(std::chrono::milliseconds(20));
    }
    executor.remove_node(node);
  } catch (const std::exception & error) {
    RCLCPP_FATAL(rclcpp::get_logger("device_bridge"), "%s", error.what());
    rclcpp::shutdown();
    return 1;
  }
  rclcpp::shutdown();
  return 0;
}
