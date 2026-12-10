// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

#include "orpheus/export.h"

namespace orpheus::core::otio {

struct ReconformTimeRange {
  double start_seconds{0.0};
  double duration_seconds{0.0};

  friend bool operator==(const ReconformTimeRange&, const ReconformTimeRange&) = default;
};

struct ReconformInsert {
  ReconformTimeRange target;
  ReconformTimeRange source;

  friend bool operator==(const ReconformInsert&, const ReconformInsert&) = default;
};

struct ReconformDelete {
  ReconformTimeRange target;

  friend bool operator==(const ReconformDelete&, const ReconformDelete&) = default;
};

struct ReconformRetime {
  ReconformTimeRange target;
  double retimed_duration_seconds{0.0};

  friend bool operator==(const ReconformRetime&, const ReconformRetime&) = default;
};

using ReconformOperationData = std::variant<ReconformInsert, ReconformDelete, ReconformRetime>;

struct ReconformOperation {
  ReconformOperationData data;
  std::string note;

  friend bool operator==(const ReconformOperation&, const ReconformOperation&) = default;
};

struct ReconformPlan {
  std::uint32_t version{1};
  std::string timeline_name;
  std::vector<ReconformOperation> operations;

  friend bool operator==(const ReconformPlan&, const ReconformPlan&) = default;
};

ORPHEUS_API ReconformPlan ParseReconformPlan(const std::string& json_text);
ORPHEUS_API std::string SerializeReconformPlan(const ReconformPlan& plan);

ORPHEUS_API ReconformPlan LoadReconformPlanFromFile(const std::string& path);
ORPHEUS_API void SaveReconformPlanToFile(const ReconformPlan& plan, const std::string& path);

} // namespace orpheus::core::otio
