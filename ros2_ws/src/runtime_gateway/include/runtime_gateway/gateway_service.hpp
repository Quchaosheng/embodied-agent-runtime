#pragma once

#include "runtime_gateway/request_registry.hpp"
#include "runtime_history/stage_event_log.hpp"

#include "robot_runtime.grpc.pb.h"

#include <functional>
#include <memory>

namespace rclcpp
{
class Node;
}

namespace runtime_history
{
class Store;
}

namespace runtime_gateway
{

class GatewayService final : public RobotRuntime::Service
{
public:
  GatewayService(
    rclcpp::Node & node, runtime_history::Store & store,
    std::function<void()> before_send = {},
    std::function<void()> before_cancel_lookup = {},
    std::function<void()> before_cancel_dispatch = {});
  ~GatewayService() override;

  grpc::Status SubmitWorkflow(
    grpc::ServerContext *, const SubmitWorkflowRequest *, SubmitWorkflowReply *) override;
  grpc::Status CancelWorkflow(
    grpc::ServerContext *, const CancelWorkflowRequest *, CancelWorkflowReply *) override;
  grpc::Status GetTask(
    grpc::ServerContext *, const GetTaskRequest *, TaskRecord *) override;
  grpc::Status GetStats(
    grpc::ServerContext *, const GetStatsRequest *, RuntimeStats *) override;
  grpc::Status ListCapabilities(
    grpc::ServerContext *, const ListCapabilitiesRequest *,
    CapabilitiesReply *) override;
  grpc::Status ResolveUncertain(
    grpc::ServerContext *, const ResolveUncertainRequest *,
    ResolveUncertainReply *) override;

  void stop_accepting();
  void cancel_active();
  // Drops ledger rows past the retry horizon. Called on a timer, not on
  // admission, so the dispatch path never pays for the retention scan.
  std::size_t prune_durable();
  void clear();
  std::size_t active_request_count() const;
  std::size_t cancel_dispatch_count() const;
  // Drops and write failures of the stage event sink, so the gateway's
  // diagnostics can report evidence that was lost instead of hiding it.
  runtime_history::StageEventLog::Stats stage_event_stats() const;

private:
  struct State;
  std::shared_ptr<State> state_;
};

}  // namespace runtime_gateway
