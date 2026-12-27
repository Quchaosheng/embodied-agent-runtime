#include "device_bridge/diagnostic_state.hpp"

#include <gtest/gtest.h>

#include <string>

namespace
{

std::string value(
  const diagnostic_msgs::msg::DiagnosticStatus & status, const std::string & key)
{
  for (const auto & item : status.values) {
    if (item.key == key) {
      return item.value;
    }
  }
  return {};
}

TEST(DeviceDiagnosticStateTest, RetryWarnsThenSuccessPreservesCounter)
{
  device_bridge::DeviceDiagnosticState state;
  state.begin_command(17);
  state.record_retry();
  auto status = state.snapshot(true);
  EXPECT_EQ(status.level, diagnostic_msgs::msg::DiagnosticStatus::WARN);
  EXPECT_EQ(value(status, "state"), "RETRYING");
  EXPECT_EQ(value(status, "active_command_id"), "17");
  EXPECT_EQ(value(status, "retry_count"), "1");

  state.record_success();
  status = state.snapshot(true);
  EXPECT_EQ(status.level, diagnostic_msgs::msg::DiagnosticStatus::OK);
  EXPECT_EQ(value(status, "active_command_id"), "0");
  EXPECT_EQ(value(status, "retry_count"), "1");
}

TEST(DeviceDiagnosticStateTest, ResetClearsTheLatchButKeepsTheCounters)
{
  device_bridge::DeviceDiagnosticState state;
  EXPECT_FALSE(state.error_latched());
  state.record_device_fault(302);
  EXPECT_TRUE(state.error_latched());
  EXPECT_EQ(state.snapshot(true).level, diagnostic_msgs::msg::DiagnosticStatus::ERROR);

  EXPECT_TRUE(state.clear_latched_error());
  EXPECT_FALSE(state.error_latched());
  EXPECT_EQ(state.snapshot(true).level, diagnostic_msgs::msg::DiagnosticStatus::OK);

  // The counters are the record of what happened; a reset must not erase them.
  const auto status = state.snapshot(true);
  EXPECT_EQ(value(status, "device_fault_count"), "1");
  EXPECT_EQ(value(status, "last_error_code"), "302");
}

TEST(DeviceDiagnosticStateTest, ResetReportsWhetherAnythingWasLatched)
{
  device_bridge::DeviceDiagnosticState state;
  // Nothing latched: a reset is a no-op that says so, not a silent success.
  EXPECT_FALSE(state.clear_latched_error());
  EXPECT_FALSE(state.error_latched());
}

TEST(DeviceDiagnosticStateTest, FailuresLatchUntilNewSuccess)
{
  device_bridge::DeviceDiagnosticState state;
  state.begin_command(18);
  state.record_ack_timeout(201);
  EXPECT_EQ(state.snapshot(true).level, diagnostic_msgs::msg::DiagnosticStatus::ERROR);
  EXPECT_EQ(value(state.snapshot(true), "ack_timeout_count"), "1");

  state.begin_command(19);
  EXPECT_EQ(state.snapshot(true).level, diagnostic_msgs::msg::DiagnosticStatus::ERROR);
  state.record_retry();
  EXPECT_EQ(state.snapshot(true).level, diagnostic_msgs::msg::DiagnosticStatus::ERROR);
  state.record_success();
  EXPECT_EQ(state.snapshot(true).level, diagnostic_msgs::msg::DiagnosticStatus::OK);
  EXPECT_EQ(value(state.snapshot(true), "ack_timeout_count"), "1");
}

TEST(DeviceDiagnosticStateTest, StopFailureAndSocketDownAreErrors)
{
  device_bridge::DeviceDiagnosticState state;
  state.begin_command(20);
  state.mark_stopping();
  EXPECT_EQ(value(state.snapshot(true), "state"), "STOPPING");
  state.record_stop_failure(204);
  EXPECT_EQ(value(state.snapshot(true), "stop_failure_count"), "1");
  EXPECT_EQ(value(state.snapshot(true), "last_error_code"), "204");
  EXPECT_EQ(state.snapshot(false).level, diagnostic_msgs::msg::DiagnosticStatus::ERROR);
  EXPECT_EQ(value(state.snapshot(false), "ready"), "false");
}

TEST(DeviceDiagnosticStateTest, SnapshotExposesStableIdentityPhasesAndKeys)
{
  device_bridge::DeviceDiagnosticState state;
  state.begin_command(21);
  EXPECT_EQ(value(state.snapshot(true), "state"), "SENDING");
  state.mark_waiting_ack();
  EXPECT_EQ(value(state.snapshot(true), "state"), "WAITING_ACK");
  state.mark_sending();
  EXPECT_EQ(value(state.snapshot(true), "state"), "SENDING");
  state.mark_waiting_ack();
  const auto status = state.snapshot(true);

  EXPECT_EQ(status.name, "runtime/device_bridge");
  EXPECT_EQ(status.hardware_id, "socketcan_bridge");
  EXPECT_EQ(value(status, "ready"), "true");
  EXPECT_EQ(value(status, "state"), "WAITING_ACK");
  EXPECT_EQ(value(status, "active_command_id"), "21");
  EXPECT_EQ(value(status, "retry_count"), "0");
  EXPECT_EQ(value(status, "ack_timeout_count"), "0");
  EXPECT_EQ(value(status, "device_fault_count"), "0");
  EXPECT_EQ(value(status, "stop_failure_count"), "0");
  EXPECT_EQ(value(status, "last_error_code"), "0");
  EXPECT_EQ(value(status, "bus_off_count"), "0");
  EXPECT_EQ(value(status, "latch_cause"), "");
  EXPECT_EQ(value(status, "latched_at_ns"), "0");
  EXPECT_EQ(status.values.size(), 11U);
}

TEST(DeviceDiagnosticStateTest, LinkCountersExtendTheSnapshotWithoutReplacingIt)
{
  device_bridge::DeviceDiagnosticState state;
  const auto base = state.snapshot(true);
  const auto extended = state.snapshot(true, 4, 2, 1);

  EXPECT_EQ(extended.values.size(), base.values.size() + 3U);
  EXPECT_EQ(value(extended, "unmatched_frames"), "4");
  EXPECT_EQ(value(extended, "overflow_frames"), "2");
  EXPECT_EQ(value(extended, "reconnects"), "1");
  // The keys a consumer already reads are unchanged.
  EXPECT_EQ(value(extended, "ready"), "true");
  EXPECT_EQ(value(extended, "state"), "IDLE");
}

TEST(DeviceDiagnosticStateTest, BusOffIsLatchedAndCounted)
{
  device_bridge::DeviceDiagnosticState state;
  state.begin_command(31);
  state.record_bus_off();
  const auto status = state.snapshot(true);

  EXPECT_EQ(status.level, diagnostic_msgs::msg::DiagnosticStatus::ERROR);
  EXPECT_EQ(value(status, "bus_off_count"), "1");
  EXPECT_EQ(value(status, "state"), "IDLE");
  EXPECT_EQ(value(status, "active_command_id"), "0");
}

TEST(DeviceDiagnosticStateTest, FaultsAreCumulativeAndTransportDoesNotChangeCounters)
{
  device_bridge::DeviceDiagnosticState state;
  state.begin_command(22);
  state.record_device_fault(301);
  state.begin_command(23);
  state.record_device_fault(302);
  state.begin_command(24);
  state.record_transport_error(200);
  const auto status = state.snapshot(true);

  EXPECT_EQ(status.level, diagnostic_msgs::msg::DiagnosticStatus::ERROR);
  EXPECT_EQ(value(status, "device_fault_count"), "2");
  EXPECT_EQ(value(status, "ack_timeout_count"), "0");
  EXPECT_EQ(value(status, "stop_failure_count"), "0");
  EXPECT_EQ(value(status, "last_error_code"), "200");
}

TEST(DeviceDiagnosticStateTest, LatchRecordsCauseAndTimeAndSurvivesClear)
{
  device_bridge::DeviceDiagnosticState state;
  EXPECT_FALSE(state.latch_info().latched);
  state.begin_command(41);
  state.record_device_fault(301);
  const auto latched = state.latch_info();
  EXPECT_TRUE(latched.latched);
  EXPECT_EQ(latched.cause, "device_fault");
  EXPECT_GT(latched.latched_at_ns, 0);
  auto status = state.snapshot(true);
  EXPECT_EQ(value(status, "latch_cause"), "device_fault");
  EXPECT_EQ(value(status, "latched_at_ns"), std::to_string(latched.latched_at_ns));

  // Clearing releases the latch; the cause and time stay as the record of what
  // the reset cleared.
  EXPECT_TRUE(state.clear_latched_error());
  const auto cleared = state.latch_info();
  EXPECT_FALSE(cleared.latched);
  EXPECT_EQ(cleared.cause, "device_fault");
  EXPECT_EQ(cleared.latched_at_ns, latched.latched_at_ns);
}

TEST(DeviceDiagnosticStateTest, EveryLatchingFailureNamesItsCause)
{
  device_bridge::DeviceDiagnosticState ack;
  ack.record_ack_timeout(201);
  EXPECT_EQ(ack.latch_info().cause, "ack_timeout");

  device_bridge::DeviceDiagnosticState stop;
  stop.record_stop_failure(204);
  EXPECT_EQ(stop.latch_info().cause, "stop_failure");

  device_bridge::DeviceDiagnosticState transport;
  transport.record_transport_error(200);
  EXPECT_EQ(transport.latch_info().cause, "transport_error");

  device_bridge::DeviceDiagnosticState bus;
  bus.record_bus_off();
  EXPECT_EQ(bus.latch_info().cause, "bus_off");
}

// Identifiers come from the network. A quote in one must not be able to break
// the surrounding record, or the offline adapter rejects the whole capture.
TEST(DeviceDiagnosticStateTest, ConfirmedCancellationClearsLatchedError)
{
  device_bridge::DeviceDiagnosticState state;
  state.begin_command(25);
  state.record_ack_timeout(201);
  state.begin_command(26);
  state.record_canceled();
  const auto status = state.snapshot(true);

  EXPECT_EQ(status.level, diagnostic_msgs::msg::DiagnosticStatus::OK);
  EXPECT_EQ(value(status, "state"), "IDLE");
  EXPECT_EQ(value(status, "active_command_id"), "0");
  EXPECT_EQ(value(status, "last_error_code"), "0");
}

}
