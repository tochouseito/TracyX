#include "tracyx/Comparison.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <numeric>
#include <tuple>
#include <vector>

namespace tracyx
{
namespace
{

using Groups = std::map<uint64_t, std::vector<uint64_t>>;

struct Samples
{
    Groups frame;
    Groups present;
    Groups gpuWork;
};

Samples Collect( const Session& session )
{
    Samples samples;
    std::vector<std::tuple<uint64_t, uint64_t, uint64_t>> anchors;
    for( const auto& event : session.events )
    {
        if( event.process != session.manifest.process ) continue;
        if( event.kind == EventKind::FrameAnchor && event.normalizedNs && !event.frameLinks.empty() )
            anchors.emplace_back( event.frameLinks.front().seriesId, event.frameLinks.front().frameId, *event.normalizedNs );
        else if( event.source == Source::PresentMon && event.kind == EventKind::Present &&
            event.displayStatus == DisplayStatus::Displayed && event.displayIntervalNs )
            samples.present[event.swapChainId].push_back( *event.displayIntervalNs );
        else if( event.kind == EventKind::GpuWork && event.commandListId != 0 &&
            event.normalizedNs && event.normalizedEndNs &&
            *event.normalizedEndNs >= *event.normalizedNs )
            samples.gpuWork[event.queueId].push_back( *event.normalizedEndNs - *event.normalizedNs );
    }
    std::sort( anchors.begin(), anchors.end() );
    for( size_t index = 1; index < anchors.size(); ++index )
    {
        const auto [series, frame, time] = anchors[index];
        const auto [previousSeries, previousFrame, previousTime] = anchors[index - 1];
        if( series == previousSeries && frame == previousFrame + 1 && time > previousTime )
            samples.frame[series].push_back( time - previousTime );
    }
    return samples;
}

MetricDistribution Distribution( std::vector<uint64_t> values )
{
    MetricDistribution result;
    result.count = values.size();
    if( values.empty() ) return result;
    std::sort( values.begin(), values.end() );
    result.meanNs = std::accumulate( values.begin(), values.end(), 0.0 ) / values.size();
    const auto percentile = [&]( double fraction ) {
        const auto rank = static_cast<size_t>( std::ceil( fraction * values.size() ) );
        return values[std::max<size_t>( 1, rank ) - 1];
    };
    result.p50Ns = percentile( 0.50 );
    result.p95Ns = percentile( 0.95 );
    result.p99Ns = percentile( 0.99 );
    return result;
}

MetricDistribution Selected( Groups& groups, std::optional<uint64_t> selected,
    std::vector<uint64_t>& ids, const std::string& label, std::vector<std::string>& warnings )
{
    for( const auto& group : groups ) ids.push_back( group.first );
    if( !selected && ids.size() == 1 ) selected = ids.front();
    if( selected )
    {
        const auto entry = groups.find( *selected );
        if( entry != groups.end() ) return Distribution( std::move( entry->second ) );
        warnings.push_back( label + " selection is unavailable" );
    }
    else if( !ids.empty() ) warnings.push_back( "Select " + label + " before comparing" );
    return {};
}

MetricComparison Metric( Groups& before, Groups& after, const MetricFilter& filter,
    const std::string& label, std::vector<std::string>& warnings )
{
    MetricComparison result;
    result.before = Selected( before, filter.before, result.beforeIds, "baseline " + label, warnings );
    result.after = Selected( after, filter.after, result.afterIds, "current " + label, warnings );
    // 欠測は実測値 0 ns と異なる。分母が 0 のときも比率を算出しない
    if( result.before.count && result.after.count )
    {
        if( result.before.p95Ns != 0 )
            result.p95ChangePercent = 100.0 * ( static_cast<double>( result.after.p95Ns ) / result.before.p95Ns - 1.0 );
        if( result.before.p99Ns != 0 )
            result.p99ChangePercent = 100.0 * ( static_cast<double>( result.after.p99Ns ) / result.before.p99Ns - 1.0 );
        if( !result.p95ChangePercent || !result.p99ChangePercent )
            warnings.push_back( label + " has a zero baseline percentile" );
    }
    return result;
}

bool HasLoss( const SessionManifest& manifest )
{
    return manifest.lostEvents || manifest.viewerDrops || manifest.queueDrops || manifest.bridgeMissing || manifest.d3d12DecodeErrors ||
        manifest.dxgkDecodeErrors;
}

} // namespace

SessionComparison CompareSessions( const Session& before, const Session& after, const ComparisonFilters& filters )
{
    SessionComparison result;
    auto baseline = Collect( before );
    auto current = Collect( after );
    result.frame = Metric( baseline.frame, current.frame, filters.series, "frame series", result.warnings );
    result.present = Metric( baseline.present, current.present, filters.swapChain, "swap chain", result.warnings );
    result.gpuWork = Metric( baseline.gpuWork, current.gpuWork, filters.queue, "GPU queue", result.warnings );

    const auto conditions = [&]( const char* name, const std::string& a, const std::string& b, bool mayDiffer ) {
        if( a.empty() || b.empty() ) result.warnings.emplace_back( std::string( name ) + " metadata missing" );
        else if( !mayDiffer && a != b ) result.warnings.emplace_back( std::string( name ) + " differs" );
    };
    conditions( "Build SHA", before.manifest.buildSha, after.manifest.buildSha, true );
    conditions( "Environment", before.manifest.environment, after.manifest.environment, false );
    conditions( "GPU", before.manifest.gpuName, after.manifest.gpuName, false );
    conditions( "Driver", before.manifest.driverVersion, after.manifest.driverVersion, false );
    conditions( "Scene", before.manifest.scene, after.manifest.scene, false );
    conditions( "Mode", before.manifest.captureMode, after.manifest.captureMode, false );
    if( HasLoss( before.manifest ) || HasLoss( after.manifest ) )
        result.warnings.emplace_back( "One or both sessions have dropped or undecoded events" );
    if( before.manifest.presentMonDropped || after.manifest.presentMonDropped )
        result.warnings.emplace_back( "One or both sessions include dropped presents" );
    if( !before.manifest.clockResidualNs || !after.manifest.clockResidualNs )
        result.warnings.emplace_back( "Clock residual not measured in one or both sessions" );
    if( before.manifest.clockResidualNs > 1'000'000 || after.manifest.clockResidualNs > 1'000'000 )
        result.warnings.emplace_back( "Clock residual exceeds 1 ms" );
    if( result.frame.before.count < 30 || result.frame.after.count < 30 )
        result.warnings.emplace_back( "Frame sample count below 30" );
    if( result.present.before.count == 0 || result.present.after.count == 0 )
        result.warnings.emplace_back( "Present interval unavailable in one or both sessions" );
    if( result.gpuWork.before.count == 0 || result.gpuWork.after.count == 0 )
        result.warnings.emplace_back( "GPU work duration unavailable in one or both sessions" );
    return result;
}

} // namespace tracyx
