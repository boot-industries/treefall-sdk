// SPDX-License-Identifier: MIT
#pragma once

// Analysis helpers that judge a lossy decode against the synthetic source it was made from:
// alignment (integer-lag cross-correlation), error floor (windowed error ratio) and onset
// position. Pure functions over float spans.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace orpheus::tests::support {

// One channel out of interleaved frames.
inline std::vector<float> ExtractChannel(std::span<const float> interleaved, std::size_t channels,
                                         std::size_t channel) {
  std::vector<float> output;
  if (channels == 0 || channel >= channels) {
    return output;
  }
  output.reserve(interleaved.size() / channels);
  for (std::size_t i = channel; i < interleaved.size(); i += channels) {
    output.push_back(interleaved[i]);
  }
  return output;
}

inline double MaxAbsDifference(std::span<const float> a, std::span<const float> b) {
  const std::size_t count = std::min(a.size(), b.size());
  double worst = 0.0;
  for (std::size_t i = 0; i < count; ++i) {
    worst = std::max(worst, std::fabs(static_cast<double>(a[i]) - static_cast<double>(b[i])));
  }
  return worst;
}

struct CorrelationPeak {
  // decoded[n + lag] best matches source[n]: a positive lag means the decoded signal is late.
  std::int64_t lag = 0;
  // Normalised correlation at the peak, in [-1, 1].
  double correlation = 0.0;
};

// Integer-lag cross-correlation between one decoded channel and the matching source channel.
// The source window is [centre_frame - half_window, centre_frame + half_window) clipped to the
// source; lags -max_lag..+max_lag are tried (use at least 2048). Each lag is normalised by the
// energy of the samples it overlaps, so the peak does not favour lags that overlap more. A tie
// goes to the smaller |lag|.
inline CorrelationPeak CrossCorrelationPeak(std::span<const float> decoded,
                                            std::span<const float> source, std::size_t centre_frame,
                                            std::size_t half_window, std::int64_t max_lag = 2048) {
  const std::int64_t begin = centre_frame > half_window
                                 ? static_cast<std::int64_t>(centre_frame - half_window)
                                 : std::int64_t{0};
  const std::int64_t end = std::min(static_cast<std::int64_t>(centre_frame + half_window),
                                    static_cast<std::int64_t>(source.size()));
  const std::int64_t decoded_size = static_cast<std::int64_t>(decoded.size());
  CorrelationPeak best;
  bool have_best = false;
  for (std::int64_t step = 0; step <= 2 * max_lag; ++step) {
    // 0, -1, +1, -2, +2, ...
    const std::int64_t lag = step == 0 ? 0 : ((step & 1) != 0 ? -((step + 1) / 2) : step / 2);
    const std::int64_t lo = std::max(begin, -lag);
    const std::int64_t hi = std::min(end, decoded_size - lag);
    if (hi <= lo) {
      continue;
    }
    double cross = 0.0;
    double source_energy = 0.0;
    double decoded_energy = 0.0;
    for (std::int64_t n = lo; n < hi; ++n) {
      const double s = static_cast<double>(source[static_cast<std::size_t>(n)]);
      const double d = static_cast<double>(decoded[static_cast<std::size_t>(n + lag)]);
      cross += s * d;
      source_energy += s * s;
      decoded_energy += d * d;
    }
    const double norm = std::sqrt(source_energy * decoded_energy);
    const double correlation = norm > 0.0 ? cross / norm : 0.0;
    if (!have_best || correlation > best.correlation) {
      best = CorrelationPeak{lag, correlation};
      have_best = true;
    }
  }
  return best;
}

// 10 * log10(signal energy / error energy) over source[start, start + length), where the error
// is decoded - source and both spans are indexed by the same frame. The window is clipped to the
// shorter span. Zero error gives +infinity; zero signal with some error gives -infinity.
inline double WindowedErrorRatioDb(std::span<const float> decoded, std::span<const float> source,
                                   std::size_t start, std::size_t length) {
  const std::size_t limit = std::min(decoded.size(), source.size());
  if (start >= limit) {
    return std::numeric_limits<double>::infinity(); // an empty window has no error
  }
  const std::span<const float> source_window =
      source.subspan(start, std::min(limit - start, length));
  double signal = 0.0;
  double error = 0.0;
  const float* decoded_sample = decoded.data() + start;
  for (const float source_sample : source_window) {
    const double s = static_cast<double>(source_sample);
    const double e = static_cast<double>(*decoded_sample++) - s;
    signal += s * s;
    error += e * e;
  }
  if (error == 0.0) {
    return std::numeric_limits<double>::infinity();
  }
  if (signal == 0.0) {
    return -std::numeric_limits<double>::infinity();
  }
  return 10.0 * std::log10(signal / error);
}

// Largest RMS over any full `window` of samples of x: the "burst level" of EstimateOnset.
inline double EnvelopePeak(std::span<const float> x, std::size_t window = 32) {
  if (window == 0) {
    return 0.0;
  }
  double sum = 0.0;
  double peak = 0.0;
  for (std::size_t i = 0; i < x.size(); ++i) {
    const double v = static_cast<double>(x[i]);
    sum += v * v;
    if (i >= window) {
      const double old = static_cast<double>(x[i - window]);
      sum -= old * old;
    }
    if (i + 1 >= window) {
      peak = std::max(peak, std::sqrt(std::max(sum, 0.0) / static_cast<double>(window)));
    }
  }
  return peak;
}

// First frame at which the RMS envelope over the trailing `window` samples reaches
// fraction * level; `level` 0 means the envelope peak of x itself. For a step onset at frame M the
// result is about M + fraction^2 * window, so compare the estimate of a decoded signal with the
// estimate of its source (same window, fraction and level) rather than with M. Returns
// nullopt when the envelope never reaches the threshold.
inline std::optional<std::size_t> EstimateOnset(std::span<const float> x, std::size_t window = 32,
                                                double fraction = 0.5, double level = 0.0) {
  if (window == 0) {
    return std::nullopt;
  }
  const double reference = level > 0.0 ? level : EnvelopePeak(x, window);
  if (reference <= 0.0) {
    return std::nullopt;
  }
  const double threshold = fraction * reference;
  double sum = 0.0;
  for (std::size_t i = 0; i < x.size(); ++i) {
    const double v = static_cast<double>(x[i]);
    sum += v * v;
    if (i >= window) {
      const double old = static_cast<double>(x[i - window]);
      sum -= old * old;
    }
    if (i + 1 >= window &&
        std::sqrt(std::max(sum, 0.0) / static_cast<double>(window)) >= threshold) {
      return i;
    }
  }
  return std::nullopt;
}

} // namespace orpheus::tests::support
