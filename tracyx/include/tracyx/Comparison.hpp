#pragma once

#include "tracyx/Session.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace tracyx
{

struct MetricDistribution
{
    size_t count = 0;
    double meanNs = 0;
    uint64_t p50Ns = 0;
    uint64_t p95Ns = 0;
    uint64_t p99Ns = 0;
};

struct MetricFilter
{
    std::optional<uint64_t> before;
    std::optional<uint64_t> after;
};

struct ComparisonFilters
{
    MetricFilter series;
    MetricFilter swapChain;
    MetricFilter queue;
};

struct MetricComparison
{
    MetricDistribution before;
    MetricDistribution after;
    std::optional<double> p95ChangePercent;
    std::optional<double> p99ChangePercent;
    std::vector<uint64_t> beforeIds;
    std::vector<uint64_t> afterIds;
};

struct SessionComparison
{
    MetricComparison frame;
    MetricComparison present;
    MetricComparison gpuWork;
    std::vector<std::string> warnings;
};

/// @brief 複数系列の混合を防ぎ、候補が一つの軸だけ自動で選択する
SessionComparison CompareSessions( const Session& before, const Session& after,
    const ComparisonFilters& filters = {} );

} // namespace tracyx
