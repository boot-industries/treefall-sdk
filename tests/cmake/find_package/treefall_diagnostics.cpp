// SPDX-License-Identifier: MIT
#include <treefall/performance_monitor.h>
#include <treefall/realtime_diagnostics.h>
#include <treefall/true_peak_meter.h>

#include <cmath>
#include <type_traits>

int main() {
  static_assert(std::is_trivially_copyable_v<treefall::RealtimeDiagnosticsSnapshot>);
  treefall::RealtimeDiagnostics diagnostics;
  diagnostics.recordCallback(64, 48000);
  const auto snapshot = diagnostics.snapshot();
  if (snapshot.callback_count != 1 || snapshot.last_buffer_frames != 64 ||
      snapshot.last_sample_rate != 48000 || snapshot.callback_over_budget_count != 0 ||
      snapshot.callback_p99_over_budget_count != 0) {
    return 1;
  }
  // Omitted timing is unobserved, not proof that the callback met its budget.
  // The legacy "p99" field counts half-budget exceedances, never a percentile.
  diagnostics.recordCallback(64, 48000, 333334);
  diagnostics.recordCallback(64, 48000, 666667);
  const auto timed = diagnostics.snapshot();
  if (timed.callback_over_budget_count != 2 || timed.callback_p99_over_budget_count != 1) {
    return 2;
  }

  auto monitor = treefall::createStandalonePerformanceMonitor();
  monitor->recordAudioCallback(1000, 1000, 2, 48000, 512);
  if (std::fabs(monitor->getMetrics().latencyMs - 10.666667f) > 0.00001f) {
    return 3;
  }
  monitor->resetPeakCpuUsage();
  if (monitor->getPeakCpuUsage() != 100.0f) {
    return 4;
  }
  monitor->recordAudioCallback(0, 1000, 2, 0, 2048);
  if (monitor->getPeakCpuUsage() != 10.0f ||
      std::fabs(monitor->getMetrics().latencyMs - 10.666667f) > 0.00001f) {
    return 5;
  }
  monitor->recordHostProcessing(2000, 1000, 2);
  const auto metrics = monitor->getMetrics();
  if (metrics.totalSamplesProcessed != 512 + 2048 || metrics.hostProcessingCount != 1 ||
      metrics.hostDeadlineMissCount != 1 || std::fabs(metrics.latencyMs - 10.666667f) > 0.00001f) {
    return 6;
  }

  // A full-scale sine at a quarter of the sample rate, sampled 45 degrees off its
  // peaks: the samples stay at 0.7071, the peak between them is 1.
  treefall::TruePeakMeter truePeak;
  float peak = 0.0f;
  for (int index = 0; index < 64; ++index) {
    peak = std::fmax(peak, truePeak.process(index % 4 < 2 ? 0.70710678f : -0.70710678f));
  }
  if (peak < 0.95f || peak > 1.2f) {
    return 7;
  }
  return 0;
}
