#include "TracyXPanel.hpp"

#include "tracyx/Clock.hpp"
#include "tracyx/Correlation.hpp"

#include "../profiler/TracyViewData.hpp"
#include "../../../server/TracyWorker.hpp"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <optional>
#include <set>
#include <tuple>
#include <unordered_map>
#include <utility>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <Windows.h>
#  include <shellapi.h>
#endif

namespace tracy::tracyx_viewer
{
namespace
{

std::optional<uint64_t> ToQpc( uint64_t timestamp, tracyx::ClockDomain clock, const tracyx::SessionManifest& manifest )
{
    if( clock == tracyx::ClockDomain::WindowsQpc ) return timestamp;
    if( clock != tracyx::ClockDomain::DxTimingNs || manifest.qpcFrequency == 0 ) return std::nullopt;
    const auto ticks = std::round( static_cast<long double>( timestamp ) * manifest.qpcFrequency / 1'000'000'000.0L );
    if( ticks < 0 || ticks > static_cast<long double>( std::numeric_limits<uint64_t>::max() ) ) return std::nullopt;
    return static_cast<uint64_t>( ticks );
}

const char* KindName( tracyx::EventKind kind )
{
    switch( kind )
    {
    case tracyx::EventKind::FrameAnchor: return "Frame anchor";
    case tracyx::EventKind::GpuWork: return "GPU work";
    case tracyx::EventKind::QueueSubmit: return "Queue submit";
    case tracyx::EventKind::Present: return "Present";
    case tracyx::EventKind::PsoCompile: return "PSO compile";
    case tracyx::EventKind::Residency: return "Residency";
    case tracyx::EventKind::RuntimeError: return "Runtime error";
    case tracyx::EventKind::CustomCounter: return "Counter";
    case tracyx::EventKind::StorageRead: return "Storage read";
    case tracyx::EventKind::StorageSubmit: return "Storage submit";
    case tracyx::EventKind::ResourceCreate: return "Resource create";
    case tracyx::EventKind::ResourceDestroy: return "Resource destroy";
    default: return "Unknown";
    }
}

const char* SourceName( tracyx::Source source )
{
    switch( source )
    {
    case tracyx::Source::Bridge: return "Frame Bridge";
    case tracyx::Source::DxEtw: return "DX ETW";
    case tracyx::Source::PresentMon: return "PresentMon";
    case tracyx::Source::Pix: return "PIX";
    default: return "Unknown";
    }
}

const char* ClockName( tracyx::ClockDomain clock )
{
    switch( clock )
    {
    case tracyx::ClockDomain::WindowsQpc: return "Windows QPC ticks";
    case tracyx::ClockDomain::DxTimingNs: return "DxTiming absolute ns";
    case tracyx::ClockDomain::Tracy: return "Tracy ns";
    case tracyx::ClockDomain::Gpu: return "GPU ticks";
    case tracyx::ClockDomain::PresentMon: return "PresentMon";
    default: return "Unknown";
    }
}

} // namespace

Panel::~Panel()
{
    StopLive();
}

void Panel::StopLive()
{
    m_liveRunning.store( false );
#ifdef _WIN32
    if( m_liveThread.joinable() ) CancelSynchronousIo( m_liveThread.native_handle() );
#endif
    if( m_liveThread.joinable() ) m_liveThread.join();
    m_livePid = 0;
    m_liveDisconnected = false;
    m_liveQueue.clear();
    m_receivingGeneration = {};
    m_liveError.clear();
    m_viewerDrops = 0;
}

/// @brief Session の世代変更や履歴の削除後は、旧配列の添字を一切参照しない
void Panel::ResetAlignment()
{
    m_lastFrames = nullptr;
    m_alignmentAnchors.clear();
    m_aligned.clear();
    m_prefixEnd.clear();
    m_frameIdByIndex.clear();
    m_seriesIds.clear();
    m_seriesScanned = 0;
    m_selected = m_hovered = 0;
    m_lastAlignedId = 0;
    m_lastHoverFrameId = 0;
    m_anchorCount = m_unaligned = m_processMismatch = m_unconvertibleClock = m_outsideAnchors = 0;
    m_diagnosticReport = {};
    m_checkedCueIdsForAlignment = false;
    m_session.manifest.clockResidualNs = m_savedResidual;
    m_lastAlignment = {};
}

void Panel::ResetSession()
{
    m_window = {};
    m_liveGeneration = {};
    m_liveBacklog = 0;
    m_session = {};
    m_loaded = false;
    m_sessionDirectory.clear();
    m_pixCaptures.clear();
    m_pixLinks.clear();
    m_pixPath.fill( 0 );
    m_comparison = {};
    m_filters = {};
    m_comparisonError.clear();
    m_hasComparison = false;
    m_lanePage = 0;
    m_selectedFrames = nullptr;
    m_selectedFrame = -1;
    m_focusFrameDetails = false;
    m_baselineFrame = 0;
    m_seriesId = 0;
    m_savedResidual.reset();
    ResetAlignment();
}

void Panel::StartLive( uint32_t pid )
{
#ifdef _WIN32
    if( m_livePid != 0 || pid == 0 ) return;
    m_livePid = pid;
    m_liveRunning.store( true );
    m_liveThread = std::thread( [this, pid]() {
        const auto name = std::wstring( L"\\\\.\\pipe\\TracyX." ) + std::to_wstring( pid );
        const auto recordError = [this]( std::string message ) {
            std::lock_guard lock( m_liveMutex );
            m_liveError = std::move( message );
        };
        while( m_liveRunning.load() )
        {
            if( !WaitNamedPipeW( name.c_str(), 500 ) )
            {
                const auto error = GetLastError();
                if( error == ERROR_ACCESS_DENIED ) recordError( "Live Agent pipe access denied; use the target's logon session" );
                else recordError( "Live Agent pipe unavailable (Win32 " + std::to_string( error ) + ")" );
                std::this_thread::sleep_for( std::chrono::milliseconds( 250 ) );
                continue;
            }
            const auto pipe = CreateFileW( name.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr );
            if( pipe == INVALID_HANDLE_VALUE )
            {
                const auto error = GetLastError();
                if( error == ERROR_ACCESS_DENIED ) recordError( "Live Agent pipe access denied; use the target's logon session" );
                else recordError( "Cannot connect to Live Agent pipe (Win32 " + std::to_string( error ) + ")" );
                continue;
            }
            while( m_liveRunning.load() )
            {
                tracyx::WireBatch batch;
                auto* bytes = reinterpret_cast<char*>( &batch );
                DWORD total = 0;
                while( total < sizeof( batch ) && m_liveRunning.load() )
                {
                    DWORD read = 0;
                    if( !ReadFile( pipe, bytes + total, static_cast<DWORD>( sizeof( batch ) - total ), &read, nullptr ) || read == 0 ) break;
                    total += read;
                }
                if( total != sizeof( batch ) ) break;
                if( !tracyx::ValidWireBatch( batch, pid ) )
                {
                    recordError( "Live Agent sent an invalid or incompatible batch" );
                    break;
                }
                m_liveDisconnected.store( false );
                std::lock_guard lock( m_liveMutex );
                m_liveError.clear();
                const auto generation = tracyx::LiveGeneration::Of( batch );
                if( m_receivingGeneration != generation )
                {
                    m_receivingGeneration = generation;
                    m_liveQueue.clear();
                    m_viewerDrops = 0;
                }
                if( m_liveQueue.size() >= 64 ) { m_viewerDrops += batch.count; continue; }
                m_liveQueue.push_back( std::move( batch ) );
            }
            CloseHandle( pipe );
            if( m_liveRunning.load() ) m_liveDisconnected.store( true );
        }
    } );
#else
    (void)pid;
#endif
}

void Panel::PollLive( Worker& worker, const FrameData* frames )
{
    std::deque<tracyx::WireBatch> pending;
    std::string liveError;
    uint64_t drops;
    {
        std::lock_guard lock( m_liveMutex );
        pending.swap( m_liveQueue );
        liveError = m_liveError;
        drops = m_viewerDrops;
    }
    for( const auto& batch : pending )
    {
        const auto generation = tracyx::LiveGeneration::Of( batch );
        if( m_liveGeneration != generation )
        {
            if( m_loaded && m_liveGeneration.process != generation.process )
            {
                m_cueFrames = {};
                m_cueFrames.Update( worker );
            }
            ResetSession();
            m_liveGeneration = generation;
        }
        m_session.manifest.process = generation.process;
        m_session.manifest.qpcFrequency = batch.qpcFrequency;
        m_session.manifest.qpcOrigin = batch.qpcOrigin;
        m_session.manifest.lostEvents = batch.lostEvents;
        m_session.manifest.queueDrops = batch.queueDrops;
        m_session.manifest.bridgeMissing = batch.bridgeMissing;
        m_session.manifest.d3d12Events = batch.d3d12Events;
        m_session.manifest.dxgkEvents = batch.dxgkEvents;
        m_session.manifest.d3d12DecodeErrors = batch.d3d12DecodeErrors;
        m_session.manifest.dxgkDecodeErrors = batch.dxgkDecodeErrors;
        m_session.manifest.presentMonState = batch.presentMonState;
        m_session.manifest.presentMonFrames = batch.presentMonFrames;
        m_session.manifest.presentMonDropped = batch.presentMonDropped;
        m_session.manifest.presentMonError = batch.presentMonError;
        m_liveBacklog = batch.backlog;
        m_loaded = true;
        m_window.Append( m_session.events, batch );
    }
    m_session.manifest.viewerDrops = drops;
    const size_t removed = m_window.Trim( m_session.events, static_cast<size_t>( m_historyLimit ) );
    if( removed )
    {
        const auto selected = m_selected;
        ResetAlignment();
        if( selected > removed ) m_selected = selected - removed;
        m_hasComparison = false;
    }
    const auto now = std::chrono::steady_clock::now();
    if( frames && m_window.anchors >= 2 && ( m_window.lastEvent != m_lastAlignedId || m_anchorCount < 2 ) &&
        now - m_lastAlignment >= std::chrono::milliseconds( 500 ) )
    {
        Align( worker, frames );
        m_lastAlignedId = m_window.lastEvent;
        m_lastAlignment = now;
    }
    else if( !pending.empty() && m_anchorCount < 2 ) m_status = "Live Agent connected; waiting for FrameMark anchors";
    if( !liveError.empty() ) m_status = liveError;
    else if( pending.empty() && m_liveDisconnected.load() && m_loaded )
        m_status = "Live Agent disconnected; saved session may be available";
}

void Panel::Load( const std::filesystem::path& directory )
{
    ResetSession();
    if( directory.empty() )
    {
        m_status = "Select a saved session directory before loading.";
        return;
    }
    tracyx::Session loaded;
    std::string error;
    if( !tracyx::LoadSession( directory, loaded, error ) )
    {
        m_status = error;
        m_loaded = false;
        m_aligned.clear();
        return;
    }
    if( !loaded.manifest.tracyFile.empty() && !std::filesystem::exists( directory / loaded.manifest.tracyFile ) )
    {
        m_status = "The referenced .tracy file is missing";
        m_loaded = false;
        return;
    }
    m_savedResidual = loaded.manifest.clockResidualNs;
    m_session = std::move( loaded );
    m_sessionDirectory = directory;
    m_pixCaptures.clear();
    std::string pixError;
    if( std::filesystem::exists( directory / "pix-captures.jsonl" ) &&
        !tracyx::LoadPixCaptures( directory / "pix-captures.jsonl", m_pixCaptures, pixError ) )
        m_status = pixError;
    else m_status = "Session loaded";
    RefreshPixLinks();
    m_loaded = true;
    m_aligned.clear();
    m_frameIdByIndex.clear();
    m_anchorCount = 0;
    m_selected = 0;
    m_seriesId = 0;
    m_lastHoverFrameId = 0;
    m_diagnosticReport = {};
    m_hasComparison = false;
}

void Panel::RefreshPixLinks()
{
    std::vector<tracyx::FrameAnchorRecord> anchors;
    for( const auto& event : m_session.events )
    {
        if( event.kind != tracyx::EventKind::FrameAnchor || event.frameLinks.empty() || !event.rawEndTimestamp ) continue;
        const auto& link = event.frameLinks.front();
        anchors.push_back( { link.frameId, event.rawTimestamp, *event.rawEndTimestamp, link.seriesId } );
    }
    m_pixLinks.clear();
    m_pixLinks.reserve( m_pixCaptures.size() );
    for( const auto& capture : m_pixCaptures )
        m_pixLinks.push_back( tracyx::FindPixCaptureFrames( capture, anchors ) );
}

void Panel::OpenPixCapture( size_t index )
{
    if( index >= m_pixCaptures.size() ) return;
    const auto& capture = m_pixCaptures[index];
    const auto file = m_sessionDirectory / std::filesystem::u8path( capture.fileName );
    std::error_code ec;
    if( !capture.completed || file.extension() != L".wpix" ||
        !std::filesystem::is_regular_file( std::filesystem::symlink_status( file, ec ) ) )
    {
        m_status = "The selected .wpix file is unavailable";
        return;
    }
#ifdef _WIN32
    const auto result = reinterpret_cast<intptr_t>( ShellExecuteW( nullptr, L"open", file.c_str(), nullptr, nullptr, SW_SHOWNORMAL ) );
    m_status = result > 32 ? "Opening capture in PIX" :
        "Windows cannot open .wpix; install PIX or repair its file association (ShellExecute " + std::to_string( result ) + ")";
#else
    m_status = "Opening .wpix requires Windows";
#endif
}

void Panel::Align( Worker& worker, const FrameData* frames )
{
    m_session.manifest.clockResidualNs = m_savedResidual;
    m_prefixEnd.clear();
    std::vector<AlignedEvent> previous;
    std::vector<AlignedAnchor> previousAnchors;
    if( m_livePid && m_lastFrames == frames && !m_alignmentAnchors.empty() )
    {
        previous.swap( m_aligned );
        previousAnchors.swap( m_alignmentAnchors );
    }
    m_alignmentAnchors.clear();
    m_lastFrames = frames;
    m_checkedCueIdsForAlignment = frames && UsesCueFrameIds( worker, *frames );
    m_aligned.clear();
    m_frameIdByIndex.clear();
    m_unaligned = 0;
    m_processMismatch = 0;
    m_unconvertibleClock = 0;
    m_outsideAnchors = 0;
    m_anchorCount = 0;
    if( !frames || !m_loaded ) return;
    if( worker.GetPid() != m_session.manifest.process.processId )
    {
        m_status = "Tracy and ETW process IDs differ; alignment is disabled";
        return;
    }

    tracyx::TracyClockFit fit( m_session.manifest.qpcFrequency );
    const auto frameCount = worker.GetFrameCount( *frames );
    std::vector<const tracyx::Event*> anchors;
    for( const auto& event : m_session.events )
    {
        if( event.kind == tracyx::EventKind::FrameAnchor && !event.frameLinks.empty() && event.rawEndTimestamp &&
            event.frameLinks.front().seriesId == m_seriesId ) anchors.push_back( &event );
    }
    std::sort( anchors.begin(), anchors.end(), []( const auto* a, const auto* b ) {
        return a->frameLinks.front().frameId < b->frameLinks.front().frameId;
    } );
    const auto maxMatchCount = std::min<size_t>( { frameCount, anchors.size(), 128 } );
    if( maxMatchCount < 2 || m_session.manifest.qpcFrequency == 0 )
    {
        m_status = "Not enough frame anchors for this capture";
        return;
    }

    // CueEngine の計測 ID が使える場合は、Capture の先頭位置や Frame の欠落に依存せずに結び付ける
    std::vector<std::pair<size_t, const tracyx::Event*>> matches;
    if( m_checkedCueIdsForAlignment )
    {
        // 表示履歴から退役した旧 Frame は検索対象にも含めない
        for( const auto* anchor : anchors )
        {
            const int index = FindFrameIndex( worker, *frames, anchor->frameLinks.front().frameId );
            if( index >= 0 ) matches.emplace_back( static_cast<size_t>( index ), anchor );
        }
    }
    if( matches.size() < 2 && m_checkedCueIdsForAlignment )
    {
        // 明示 ID があるときは再接続前の同じ間隔の Frame に誤って結び付けない
        m_status = "Waiting for matching CueEngine frame IDs";
        return;
    }
    if( matches.size() < 2 )
    {
        matches = MatchFrameIntervals( worker, *frames, anchors, maxMatchCount );
        if( matches.empty() )
        {
            m_status = "Frame sequence does not match QPC anchors";
            return;
        }
    }

    m_frameIdByIndex.reserve( matches.size() );
    tracyx::FrameCorrelator correlator;
    for( const auto& [index, anchor] : matches )
    {
        const auto begin = worker.GetFrameBegin( *frames, index );
        if( begin < 0 || ( !m_alignmentAnchors.empty() && begin <= m_alignmentAnchors.back().begin ) ||
            !fit.AddAnchor( { anchor->rawTimestamp, *anchor->rawEndTimestamp, static_cast<uint64_t>( begin ) } ) ) continue;
        ++m_anchorCount;
        const auto id = anchor->frameLinks.front().frameId;
        m_frameIdByIndex[index] = id;
        const auto end = worker.GetFrameEnd( *frames, index );
        if( m_livePid ) m_alignmentAnchors.push_back( { anchor->eventId, m_seriesId, begin, end } );
        if( end >= begin ) correlator.AddFrame( { id, m_session.manifest.process,
            static_cast<uint64_t>( begin ), static_cast<uint64_t>( end ), m_seriesId } );
    }
    if( m_anchorCount < 2 )
    {
        m_status = "At least two matching FrameMark anchors are required";
        return;
    }
    m_session.manifest.clockResidualNs = fit.MaxResidualNs();

    // 既存の局所補間区間が変わらない場合だけ、確定区間の整列結果を再利用する
    // 最新の区間は次の Anchor で補間や重なりが変わるため毎回評価する
    std::vector<bool> reused;
    if( previousAnchors.size() >= 2 && previousAnchors.size() <= m_alignmentAnchors.size() &&
        std::equal( previousAnchors.begin(), previousAnchors.end(), m_alignmentAnchors.begin() ) )
    {
        const auto lastBegin = previousAnchors.back().begin;
        reused.resize( m_session.events.size() );
        m_aligned.reserve( previous.size() );
        for( auto& item : previous )
        {
            if( item.end < lastBegin && item.uncertainty < static_cast<uint64_t>( lastBegin - item.end ) )
            {
                reused[item.index] = true;
                m_aligned.push_back( std::move( item ) );
            }
        }
    }
    const size_t retained = m_aligned.size();
    for( size_t index = 0; index < m_session.events.size(); ++index )
    {
        if( !reused.empty() && reused[index] ) continue;
        const auto& event = m_session.events[index];
        if( event.kind == tracyx::EventKind::FrameAnchor ) continue;
        if( event.process != m_session.manifest.process ) { ++m_unaligned; ++m_processMismatch; continue; }
        const auto qpcBegin = ToQpc( event.rawTimestamp, event.clock, m_session.manifest );
        const auto qpcEnd = event.rawEndTimestamp ? ToQpc( *event.rawEndTimestamp, event.clock, m_session.manifest ) : qpcBegin;
        if( !qpcBegin || !qpcEnd ) { ++m_unaligned; ++m_unconvertibleClock; continue; }
        const auto begin = fit.ToTracyNs( *qpcBegin );
        const auto end = fit.ToTracyNs( *qpcEnd );
        if( !begin || !end || end->nanoseconds < begin->nanoseconds ||
            end->nanoseconds > static_cast<uint64_t>( std::numeric_limits<int64_t>::max() ) )
        {
            ++m_unaligned;
            ++m_outsideAnchors;
            continue;
        }
        tracyx::Event mapped = event;
        mapped.normalizedNs = begin->nanoseconds;
        mapped.normalizedEndNs = end->nanoseconds;
        const uint64_t clockUncertainty = std::max( begin->uncertaintyNs, end->uncertaintyNs );
        mapped.uncertaintyNs += std::min( UINT64_MAX - mapped.uncertaintyNs, clockUncertainty );
        m_aligned.push_back( { index, static_cast<int64_t>( begin->nanoseconds ),
            static_cast<int64_t>( end->nanoseconds ), mapped.uncertaintyNs, correlator.FindLinks( mapped ) } );
    }
    const auto earlier = []( const auto& a, const auto& b ) { return a.begin < b.begin; };
    std::sort( m_aligned.begin() + retained, m_aligned.end(), earlier );
    if( retained ) std::inplace_merge( m_aligned.begin(), m_aligned.begin() + retained, m_aligned.end(), earlier );
    // 表示区間の手前から続く長い Event も含め、開始候補を二分探索できるようにする
    m_prefixEnd.reserve( m_aligned.size() );
    for( const auto& item : m_aligned )
        m_prefixEnd.push_back( m_prefixEnd.empty() ? item.end : std::max( item.end, m_prefixEnd.back() ) );
    m_status = "Tracy and ETW timestamps aligned";
}

std::vector<std::pair<size_t, const tracyx::Event*>> Panel::MatchFrameIntervals( const Worker& worker,
    const FrameData& frames, const std::vector<const tracyx::Event*>& anchors, size_t maxMatchCount ) const
{
    // Frame ID が未記録の Capture は、従来どおり FrameMark の間隔から合わせる
    const auto frameCount = worker.GetFrameCount( frames );
    const auto sampleCount = std::min<size_t>( maxMatchCount - 1, 48 );
    long double bestScore = std::numeric_limits<long double>::max();
    size_t bestOffset = 0;
    size_t bestFrameStart = 0;
    const auto frameStartLimit = std::min<size_t>( 8, frameCount - sampleCount - 1 );
    for( size_t frameStart = 0; frameStart <= frameStartLimit; ++frameStart )
    {
        const auto matchCount = std::min<size_t>( frameCount - frameStart, anchors.size() );
        for( size_t offset = 0; offset + matchCount <= anchors.size(); ++offset )
        {
            std::vector<long double> deviations;
            deviations.reserve( sampleCount );
            for( size_t i = 0; i < sampleCount; ++i )
            {
                const auto left = anchors[offset + i];
                const auto right = anchors[offset + i + 1];
                if( right->frameLinks.front().frameId != left->frameLinks.front().frameId + 1 )
                {
                    deviations.clear();
                    break;
                }
                const auto qpcDelta = static_cast<long double>( right->rawTimestamp - left->rawTimestamp ) *
                    1'000'000'000.0L / m_session.manifest.qpcFrequency;
                const auto tracyDelta = worker.GetFrameBegin( frames, frameStart + i + 1 ) -
                    worker.GetFrameBegin( frames, frameStart + i );
                deviations.push_back( std::abs( qpcDelta - tracyDelta ) );
            }
            if( deviations.size() != sampleCount ) continue;
            std::sort( deviations.begin(), deviations.end() );
            long double score = 0;
            for( size_t i = 0; i < deviations.size() - std::min<size_t>( 2, deviations.size() - 1 ); ++i ) score += deviations[i];
            if( score < bestScore ) { bestScore = score; bestOffset = offset; bestFrameStart = frameStart; }
        }
    }
    if( !std::isfinite( bestScore ) || bestScore / std::max<size_t>( 1, sampleCount - 2 ) > 2'000'000.0L )
    {
        return {};
    }
    const auto mappedCount = std::min( frameCount - bestFrameStart, anchors.size() - bestOffset );
    size_t firstGood = 0;
    while( firstGood + 1 < mappedCount )
    {
        const auto qpcDelta = static_cast<long double>( anchors[bestOffset + firstGood + 1]->rawTimestamp -
            anchors[bestOffset + firstGood]->rawTimestamp ) * 1'000'000'000.0L / m_session.manifest.qpcFrequency;
        const auto tracyDelta = worker.GetFrameBegin( frames, bestFrameStart + firstGood + 1 ) -
            worker.GetFrameBegin( frames, bestFrameStart + firstGood );
        if( std::abs( qpcDelta - tracyDelta ) <= 2'000'000.0L ) break;
        ++firstGood;
    }
    std::vector<std::pair<size_t, const tracyx::Event*>> matches;
    for( size_t i = firstGood; i < mappedCount; ++i )
    {
        const auto* anchor = anchors[bestOffset + i];
        if( i > firstGood && anchor->frameLinks.front().frameId != anchors[bestOffset + i - 1]->frameLinks.front().frameId + 1 ) break;
        matches.emplace_back( bestFrameStart + i, anchor );
    }
    return matches;
}

void Panel::PrepareFrames( const Worker& worker )
{
    m_cueFrames.Update( worker );
}

uint64_t Panel::DisplayFrameId( const Worker& worker, const FrameData& frames, int index ) const
{
    return m_cueFrames.FrameId( worker, frames, index );
}

bool Panel::UsesCueFrameIds( const Worker& worker, const FrameData& frames ) const
{
    return &frames == worker.GetFramesBase() && m_cueFrames.HasFrameIds();
}

int Panel::FindFrameIndex( const Worker& worker, const FrameData& frames, uint64_t id ) const
{
    const auto* cpu = m_cueFrames.CpuSpans( id );
    if( !cpu || !( *cpu )[2] ) return -1;
    const auto start = ( *cpu )[2]->begin;
    const auto upper = std::upper_bound( frames.frames.begin(), frames.frames.end(), start,
        []( int64_t time, const auto& frame ) { return time < frame.start; } );
    if( upper == frames.frames.begin() ) return -1;
    const int index = static_cast<int>( upper - frames.frames.begin() - 1 );
    return DisplayFrameId( worker, frames, index ) == id ? index : -1;
}

void Panel::SelectFrame( const FrameData& frames, int index )
{
    m_selectedFrames = &frames;
    m_selectedFrame = index;
    m_focusFrameDetails = true;
}

namespace
{
constexpr double MiB = 1024.0 * 1024.0;

/// @brief 基準 Frame の値がある項目だけ、現在値の右側へ差分を表示する
void Delta( double delta, const char* units )
{
    ImGui::SameLine();
    const auto color = delta > 0 ? ImVec4{ 1, 0.65f, 0.42f, 1 } : ImVec4{ 0.45f, 0.85f, 0.71f, 1 };
    ImGui::TextColored( color, "(%+.3f %s)", delta, units );
}

/// @brief 全プロセスの常駐量と計測対象の Allocator、および転送先の異なる操作を分けて表示する
void DrawMemory( const tracyx::CueFrameTrace& trace, uint64_t frame, uint64_t reference )
{
    const auto& series = trace.Memory();
    const auto now = series.find( frame );
    if( now == series.end() || !ImGui::TreeNode( "CPU memory and transfer history" ) ) return;
    const auto prior = series.find( reference );
    ImGui::TextDisabled( "Up to 120 submitted frames. Amounts in MiB." );
    using Sample = tracyx::CueMemorySample;
    const auto row = [&]( const char* title, uint64_t Sample::*member )
    {
        const bool workingSet = member == &Sample::workingSet;
        if( workingSet && !now->second.sampleFrame ) return;
        ImGui::Text( "%s   %.3f MiB", title, ( now->second.*member ) / MiB );
        if( prior != series.end() && ( !workingSet || prior->second.sampleFrame ) )
            Delta( ( double( now->second.*member ) - ( prior->second.*member ) ) / MiB, "MiB" );
        std::array<float, 120> values{};
        size_t first = values.size();
        auto it = std::next( now );
        while( first && it != series.begin() )
        {
            --it;
            if( workingSet && !it->second.sampleFrame ) break;
            values[--first] = float( ( it->second.*member ) / MiB );
        }
        if( first + 1 < values.size() )
        {
            ImGui::PushID( title );
            ImGui::PlotLines( "##bytes", values.data() + first, int( values.size() - first ), 0, nullptr, 0,
                FLT_MAX, { ImGui::GetContentRegionAvail().x, 35 } );
            ImGui::PopID();
        }
    };
    if( now->second.sampleFrame )
        ImGui::TextDisabled( "Process working set sampled on #%llu", (unsigned long long)now->second.sampleFrame );
    row( "Process working set", &Sample::workingSet );
    row( "MemoryAllocator held", &Sample::held );
    row( "MemoryAllocator allocated", &Sample::allocated );
    row( "MemoryAllocator released", &Sample::released );
    row( "CPU writes to Upload", &Sample::upload );
    row( "GPU Copy recorded", &Sample::copy );
    ImGui::TreePop();
}

/// @brief 候補数はカリング方式ごとに意味が異なるため、ビュー名とモードを必ず併記する
void DrawSceneMetrics( const tracyx::CueFrameSample& frame, const tracyx::CueFrameSample& prev )
{
    if( frame.views.empty() && frame.work.empty() && frame.triangles.empty() ) return;
    ImGui::SeparatorText( "Draw statistics" );
    for( const auto& [view, draw] : frame.views )
    {
        ImGui::Text( "%.*s / %.*s  %llu -> %llu candidates", int( view.size() ), view.data(), int( draw.mode.size() ),
            draw.mode.data(), (unsigned long long)draw.before, (unsigned long long)draw.after );
        if( auto old = prev.views.find( view ); old != prev.views.end() && old->second.mode == draw.mode )
            Delta( double( draw.after ) - old->second.after, "candidates" );
    }
    for( const auto& [view, count] : frame.triangles )
    {
        ImGui::Text( "%.*s  %llu triangles", int( view.size() ), view.data(), (unsigned long long)count );
        if( auto old = prev.triangles.find( view ); old != prev.triangles.end() )
            Delta( double( count ) - old->second, "triangles" );
    }
    for( const auto& work : frame.work )
    {
        ImGui::Text( "Prepare %.3f ms    Indirect %.*s %.3f ms    Upload %.2f KiB",
            work.prepareUs / 1000.0, int( work.indirect.size() ), work.indirect.data(),
            work.indirectUs / 1000.0, work.uploadBytes / 1024.0 );
        if( frame.work.size() == 1 && prev.work.size() == 1 )
            Delta( ( double( work.uploadBytes ) - prev.work[0].uploadBytes ) / 1024.0, "KiB" );
    }
}

/// @brief 半開区間の描画幅に変換する際に最後の Pass を含め、同じ色で Alias Slot を追えるようにする
void DrawLifetimes( const tracyx::CueGraph& graph )
{
    if( graph.passes.empty() || !ImGui::TreeNode( "Resource lifetime" ) ) return;
    ImGui::TextDisabled( "Execution order   0 ... %zu    /    hover a bar for details", graph.passes.size() - 1 );
    const float step = std::max( 1.0f, ImGui::GetContentRegionAvail().x * 0.45f ) / float( graph.passes.size() );
    for( const auto& [id, resource] : graph.resources )
    {
        if( resource.last >= graph.passes.size() ) continue;
        const auto pos = ImGui::GetCursorScreenPos();
        const float height = ImGui::GetTextLineHeight();
        const auto color = resource.slot == 0 ? IM_COL32( 126, 140, 170, 255 ) :
            ImGui::ColorConvertFloat4ToU32( ImColor::HSV( float( resource.slot % 17 ) / 17, 0.46f, 0.88f ) );
        ImGui::GetWindowDrawList()->AddRectFilled( { pos.x + step * resource.first, pos.y + 2 },
            { pos.x + step * ( resource.last + 1 ), pos.y + height - 1 }, color, 2 );
        ImGui::Dummy( { step * float( graph.passes.size() ), height } );
        if( ImGui::IsItemHovered() )
        {
            ImGui::BeginTooltip();
            ImGui::Text( "R%u   %.*s   passes %u - %u", id, int( resource.kind.size() ), resource.kind.data(),
                resource.first, resource.last );
            if( resource.slot ) ImGui::Text( "Alias slot %u   %.3f MiB", resource.slot, resource.bytes / MiB );
            ImGui::EndTooltip();
        }
        ImGui::SameLine();
        ImGui::Text( "%.*s", int( resource.name.size() ), resource.name.data() );
    }
    ImGui::TreePop();
}

/// @brief 初期・終了遷移と各 Pass の読み書き及び Queue を、実行順に展開する
void DrawGraph( const tracyx::CueGraph& graph, const tracyx::CueGraphSample& sample, const tracyx::CueGraphSample* prev )
{
    if( sample.submission )
    {
        const auto& submit = *sample.submission;
        ImGui::Text( "Slot %u    Fixed (aliased) %.2f MiB    Growing buffers %.2f MiB", submit.slot,
            graph.FixedBytes() / MiB, submit.dynamicBytes / MiB );
        if( submit.sampleFrame )
        {
            ImGui::Text( "DXGI local usage %.1f / %.1f MiB   (sample #%llu)",
                submit.localUsage / MiB, submit.budget / MiB, (unsigned long long)submit.sampleFrame );
            if( prev && prev->submission && prev->submission->sampleFrame )
                Delta( ( double( submit.localUsage ) - prev->submission->localUsage ) / MiB, "MiB" );
            if( ImGui::TreeNode( "DXGI memory history" ) )
            {
                // 選択時点より未来の計測や 500 ms の再利用区間を重複して表示しない
                std::array<float, 120> history{};
                size_t first = history.size();
                auto it = graph.memorySamples.upper_bound( submit.sampleFrame );
                while( first && it != graph.memorySamples.begin() )
                {
                    --it;
                    history[--first] = float( it->second.localUsage / MiB );
                }
                if( history.size() - first >= 2 )
                {
                    ImGui::TextDisabled( "Local usage in MiB     #%llu - #%llu", (unsigned long long)it->first,
                        (unsigned long long)submit.sampleFrame );
                    ImGui::PlotLines( "##vram", history.data() + first, int( history.size() - first ),
                        0, nullptr, 0, FLT_MAX, { ImGui::GetContentRegionAvail().x, 65 } );
                }
                else ImGui::TextDisabled( "Waiting for a second sample in this graph." );
                ImGui::TreePop();
            }
        }
    }
    ImGui::Text( "%zu passes    %zu resources    %zu dependencies    %zu state barriers",
        graph.passes.size(), graph.resources.size(), graph.dependencies.size(), graph.barriers.size() );
    DrawLifetimes( graph );
    const auto resourceName = [&]( uint32_t index ) -> std::string_view
    {
        const auto found = graph.resources.find( index );
        return found == graph.resources.end() ? "?" : found->second.name;
    };
    const auto drawPass = [&]( uint32_t order, const tracyx::CueGraphPass& pass )
    {
        ImGui::PushID( int( order ) );
        const bool open = ImGui::TreeNodeEx( "pass", ImGuiTreeNodeFlags_None, "%u  [%.*s] %.*s",
            order, int( pass.queue.size() ), pass.queue.data(), int( pass.name.size() ), pass.name.data() );
        if( auto time = sample.durations.find( order ); time != sample.durations.end() )
        {
            ImGui::SameLine();
            ImGui::Text( "%.3f ms", time->second / 1e6 );
            if( prev )
            {
                if( auto old = prev->durations.find( order ); old != prev->durations.end() )
                    Delta( ( time->second - old->second ) / 1e6, "ms" );
            }
        }
        if( open )
        {
            // 対応していない Shader 段の値は非表示にし、同一 Graph の前 Frame とだけ比較する
            if( const auto stats = sample.pipeline.find( order ); stats != sample.pipeline.end() )
            {
                constexpr std::array labels{ "IA vertices", "IA primitives", "VS invocations", "PS invocations",
                    "CS invocations", "AS invocations", "MS invocations", "MS primitives",
                    "Instance candidates", "Submitted instances", "Input meshlets", "Input triangles",
                    "Indirect draw / mesh dispatch commands" };
                static_assert( labels.size() == std::tuple_size_v<tracyx::CueGraphSample::PipelineCounters> );
                for( size_t i = 0; i < labels.size(); ++i )
                {
                    const auto count = stats->second[i];
                    if( count < 0 ) continue;
                    ImGui::Text( "%s   %lld", labels[i], (long long)count );
                    if( prev )
                    {
                        const auto old = prev->pipeline.find( order );
                        if( old != prev->pipeline.end() && old->second[i] >= 0 )
                        {
                            ImGui::SameLine();
                            ImGui::TextDisabled( "(%+lld)", (long long)( count - old->second[i] ) );
                        }
                    }
                }
            }
            const auto [depBegin, depEnd] = graph.dependencies.equal_range( order );
            for( auto it = depBegin; it != depEnd; ++it )
            {
                const auto dep = std::find_if( graph.passes.begin(), graph.passes.end(),
                    [&]( const auto& item ) { return item.second.handle == it->second; } );
                if( dep == graph.passes.end() ) ImGui::TextDisabled( "Missing dependency %u", it->second );
                else ImGui::Text( "Needs %u  [%.*s] %.*s", dep->first, int( dep->second.queue.size() ),
                    dep->second.queue.data(), int( dep->second.name.size() ), dep->second.name.data() );
                if( const auto wait = sample.waits.find( { order, it->second } ); wait != sample.waits.end() )
                    ImGui::TextColored( { 1, 0.78f, 0.42f, 1 }, "  Queue wait for fence %llu",
                        (unsigned long long)wait->second );
            }
            const auto [useBegin, useEnd] = graph.uses.equal_range( order );
            for( auto it = useBegin; it != useEnd; ++it )
            {
                const auto& use = it->second;
                const auto name = resourceName( use.resource );
                ImGui::Text( "%.*s  %.*s  (%.*s)", int( use.access.size() ), use.access.data(),
                    int( name.size() ), name.data(), int( use.state.size() ), use.state.data() );
            }
            const auto [first, last] = graph.barriers.equal_range( order );
            for( auto it = first; it != last; ++it )
            {
                const auto& b = it->second;
                const auto name = resourceName( b.resource );
                ImGui::TextDisabled( "%.*s %.*s  %.*s  %.*s -> %.*s", int( b.phase.size() ), b.phase.data(),
                    int( b.kind.size() ), b.kind.data(), int( name.size() ), name.data(), int( b.before.size() ),
                    b.before.data(), int( b.after.size() ), b.after.data() );
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    };
    // 階層表示時も各行に元の実行番号を残す。複数 Queue が重なるため合算値は経過時間と区別する
    const bool dual = std::any_of( graph.passes.begin(), graph.passes.end(),
        []( const auto& item ) { return item.second.name.starts_with( "Secondary." ); } );
    constexpr std::array groups{ "Scene View", "Game View", "Effect preview", "Shared / other" };
    for( const auto* group : groups )
    {
        size_t count = 0;
        size_t valid = 0;
        double total = 0;
        double previous = 0;
        bool comparable = prev != nullptr;
        for( const auto& [order, pass] : graph.passes )
        {
            if( graph.View( pass.name, dual ) != group ) continue;
            ++count;
            const auto time = sample.durations.find( order );
            if( time == sample.durations.end() )
            {
                comparable = false;
                continue;
            }
            ++valid;
            total += time->second / 1e6;
            if( prev && prev->durations.contains( order ) ) previous += prev->durations.at( order ) / 1e6;
            else comparable = false;
        }
        if( !count ) continue;
        const bool open = ImGui::TreeNodeEx( group, ImGuiTreeNodeFlags_DefaultOpen );
        ImGui::SameLine();
        if( valid )
        {
            ImGui::Text( "Pass sum %.3f ms   (%zu/%zu)", total, valid, count );
            if( comparable ) Delta( total - previous, "ms" );
        }
        else ImGui::TextDisabled( "No GPU times for %zu passes", count );
        if( open )
        {
            for( const auto& [order, pass] : graph.passes )
            {
                if( graph.View( pass.name, dual ) == group ) drawPass( order, pass );
            }
            ImGui::TreePop();
        }
    }
}
} // namespace

void Panel::DrawFrameDetails( const Worker& worker, const std::function<void( const FrameImage& )>& drawImage )
{
    if( m_selectedFrame < 0 || !m_selectedFrames ) return;
    const auto id = DisplayFrameId( worker, *m_selectedFrames, m_selectedFrame );
    if( id == 0 ) return;

    const auto* viewport = ImGui::GetMainViewport();
    const auto width = std::min( 650.0f, viewport->WorkSize.x * 0.85f );
    ImGui::SetNextWindowPos( { viewport->WorkPos.x + std::max( 0.0f, viewport->WorkSize.x - width - 16 ),
        viewport->WorkPos.y + 64.0f }, ImGuiCond_FirstUseEver );
    ImGui::SetNextWindowSize( { width, std::min( 760.0f, viewport->WorkSize.y * 0.8f ) }, ImGuiCond_FirstUseEver );
    if( std::exchange( m_focusFrameDetails, false ) ) ImGui::SetNextWindowFocus();
    bool open = true;
    if( ImGui::Begin( "Frame Details", &open, ImGuiWindowFlags_HorizontalScrollbar ) )
    {
        const auto timing = []( const char* label, double milliseconds ) {
            ImGui::Text( "%s  %.3f ms", label, milliseconds );
        };
        const auto metric = [&]( const char* label, const std::optional<uint64_t>& nanoseconds ) {
            if( nanoseconds ) timing( label, *nanoseconds / 1'000'000.0 );
        };

        const auto& trace = m_cueFrames.Trace( worker );
        const auto frame = trace.Frame( id );
        ImGui::Text( "CueEngine Frame %llu", static_cast<unsigned long long>( id ) );
        ImGui::SameLine();
        if( ImGui::SmallButton( "Pin as baseline" ) ) m_baselineFrame = id;
        if( m_baselineFrame )
        {
            ImGui::SameLine();
            if( ImGui::SmallButton( "Use previous frame" ) ) m_baselineFrame = 0;
        }
        const auto reference = m_baselineFrame ? m_baselineFrame : id - 1;
        const auto prev = trace.Frame( reference );
        const auto* prevCpu = m_cueFrames.CpuSpans( reference );
        if( reference ) ImGui::TextDisabled( "Changes vs. frame %llu when available", (unsigned long long)reference );
        const auto previousIndex = FindFrameIndex( worker, *m_selectedFrames, reference );
        const auto spanMs = [&]( size_t index ) {
            return ( worker.GetFrameEnd( *m_selectedFrames, index ) - worker.GetFrameBegin( *m_selectedFrames, index ) ) / 1e6;
        };
        if( static_cast<size_t>( m_selectedFrame + 1 ) < worker.GetFrameCount( *m_selectedFrames ) )
        {
            timing( "Frame interval", spanMs( m_selectedFrame ) );
            if( previousIndex >= 0 && static_cast<size_t>( previousIndex + 1 ) < worker.GetFrameCount( *m_selectedFrames ) )
                Delta( spanMs( m_selectedFrame ) - spanMs( previousIndex ), "ms" );
        }
        // 前後の Frame で補完せず、選択した区間に関連付けられた画像だけを表示する
        if( const auto* image = worker.GetFrameImage( *m_selectedFrames, m_selectedFrame ) )
        {
            if( image->frameRef == uint32_t( m_selectedFrame ) && ImGui::CollapsingHeader( "Frame image", ImGuiTreeNodeFlags_DefaultOpen ) )
                drawImage( *image );
        }
        else if( worker.GetFrameImageCount() ) ImGui::TextDisabled( "No image recorded for this frame." );
        const auto& diagnostics = trace.Diagnostics();
        if( !diagnostics.empty() )
        {
            const auto show = [&]( uint64_t number, const tracyx::CueGpuDiagnostic& entry )
            {
                const auto* graph = trace.Graph( entry.plan );
                std::string_view name = "(missing pass)";
                if( graph && graph->passes.contains( entry.pass ) ) name = graph->passes.at( entry.pass ).name;
                const auto color = entry.kind == "Assert" ? ImVec4{ 1, 0.4f, 0.32f, 1 } :
                    entry.dropped ? ImVec4{ 1, 0.76f, 0.32f, 1 } : ImVec4{ 0.5f, 0.85f, 1, 1 };
                ImGui::TextColored( color, "#%llu  Graph %llu / %u %.*s    %.*s",
                    (unsigned long long)number, (unsigned long long)entry.plan, entry.pass,
                    int( name.size() ), name.data(), int( entry.kind.size() ), entry.kind.data() );
                if( entry.dropped ) ImGui::Text( "  %u records dropped at the GPU limit", entry.dropped );
                else ImGui::Text( "  ID %u   thread (%u,%u,%u)   data (%u,%u,%u)", entry.code,
                    entry.thread[0], entry.thread[1], entry.thread[2], entry.values[0], entry.values[1], entry.values[2] );
            };
            const auto [first, end] = diagnostics.equal_range( id );
            if( first != end )
            {
                ImGui::SeparatorText( "GPU diagnostics" );
                for( auto it = first; it != end; ++it ) show( id, it->second );
            }
            if( ImGui::TreeNode( "GPU history (up to 128 previous records)" ) )
            {
                auto it = first;
                for( int i = 0; i < 128 && it != diagnostics.begin(); ++i )
                {
                    --it;
                    show( it->first, it->second );
                }
                ImGui::TreePop();
            }
        }
        ImGui::SeparatorText( "CPU" );
        const auto* cpu = m_cueFrames.CpuSpans( id );
        constexpr const char* names[] = { "Main", "Update", "Render", "DXGI.Present" };
        for( size_t i = 0; i < std::size( names ); ++i )
        {
            if( cpu && ( *cpu )[i] )
            {
                const auto& span = *( *cpu )[i];
                timing( names[i], ( span.end - span.begin ) / 1'000'000.0 );
                if( prevCpu && ( *prevCpu )[i] )
                {
                    const auto& old = *( *prevCpu )[i];
                    Delta( ( double( span.end - span.begin ) - ( old.end - old.begin ) ) / 1e6, "ms" );
                }
            }
            else ImGui::TextDisabled( "%s  unavailable", names[i] );
        }

        ImGui::SeparatorText( "PresentMon" );
        bool foundPresent = false;
        if( m_lastFrames == m_selectedFrames && cpu && ( *cpu )[2] && cpu->back() )
        {
            const auto& render = *( *cpu )[2];
            const auto& span = *cpu->back();
            // 表示完了は後続 Frame にまたがるため、Present 開始だけを CPU 区間と照合する
            constexpr int64_t maxTolerance = 1'000'000;
            auto item = std::lower_bound( m_aligned.begin(), m_aligned.end(), std::max( render.begin, span.begin - maxTolerance ),
                []( const AlignedEvent& event, int64_t begin ) { return event.begin < begin; } );
            for( ; item != m_aligned.end() && item->begin < render.end && item->begin <= span.end + maxTolerance; ++item )
            {
                const auto& event = m_session.events[item->index];
                if( event.source != tracyx::Source::PresentMon || event.kind != tracyx::EventKind::Present ) continue;
                const auto tolerance = static_cast<int64_t>( std::min( item->uncertainty, static_cast<uint64_t>( maxTolerance ) ) );
                if( item->begin < span.begin - tolerance || item->begin > span.end + tolerance ) continue;
                if( foundPresent ) ImGui::Separator();
                foundPresent = true;
                ImGui::TextUnformatted( event.displayStatus == tracyx::DisplayStatus::Dropped ? "Dropped" :
                    event.displayStatus == tracyx::DisplayStatus::Displayed ? "Displayed" : "Display status unavailable" );
                metric( "Display interval", event.displayIntervalNs );
                metric( "GPU busy", event.gpuBusyNs );
                metric( "Display latency", event.displayLatencyNs );
                if( event.rawEndTimestamp && event.displayStatus == tracyx::DisplayStatus::Displayed )
                    timing( "Present to display", ( item->end - item->begin ) / 1'000'000.0 );
            }
        }
        if( !foundPresent ) ImGui::TextDisabled( "No matched PresentMon event for this frame." );
        DrawSceneMetrics( frame, prev );
        DrawMemory( trace, id, reference );
        bool hasPlan = false;
        for( const auto& [plan, sample] : frame.graphs )
        {
            const auto* graph = trace.Graph( plan );
            if( !graph || graph->passes.empty() ) continue;
            hasPlan = true;
            const auto title = "FrameGraph " + std::to_string( plan );
            ImGui::SeparatorText( title.c_str() );
            ImGui::PushID( title.c_str() );
            const auto old = prev.graphs.find( plan );
            DrawGraph( *graph, sample, old == prev.graphs.end() ? nullptr : &old->second );
            ImGui::PopID();
        }
        if( !hasPlan || ImGui::CollapsingHeader( "All GPU messages" ) )
        {
            if( !hasPlan ) ImGui::SeparatorText( "GPU Passes" );
            for( const auto& [name, ms] : frame.passes ) ImGui::Text( "%.*s  %.3f ms", int( name.size() ), name.data(), ms );
            if( frame.passes.empty() ) ImGui::TextDisabled( "No GPU pass samples for this frame." );
        }
    }
    ImGui::End();
    if( !open ) m_selectedFrame = -1;
}

void Panel::Draw( const std::string& traceFile, Worker& worker, const FrameData* frames,
    int64_t viewBegin, int64_t viewEnd, int frameHover,
    const std::function<void( int64_t, int64_t )>& zoom,
    const std::function<void( const FrameImage& )>& drawImage )
{
    if( traceFile != m_traceFile || ( m_livePid != 0 && worker.GetPid() != m_livePid ) )
    {
        if( m_livePid != 0 || !m_traceFile.empty() )
        {
            m_cueFrames = {};
            m_cueFrames.Update( worker );
        }
        StopLive();
        ResetSession();
        m_traceFile = traceFile;
        m_autoLoadChecked = false;
    }
    if( traceFile.empty() && m_sessionDirectory.empty() )
    {
        StartLive( static_cast<uint32_t>( worker.GetPid() ) );
        PollLive( worker, frames );
    }
    if( !m_autoLoadChecked && !traceFile.empty() )
    {
        m_autoLoadChecked = true;
        const auto directory = std::filesystem::absolute( std::filesystem::u8path( traceFile ) ).parent_path();
        if( std::filesystem::exists( directory / "session.json" ) )
        {
            const auto path = directory.u8string();
            if( path.size() < m_path.size() ) std::memcpy( m_path.data(), path.c_str(), path.size() + 1 );
            Load( directory );
            if( m_loaded ) Align( worker, frames );
        }
    }
    if( m_loaded && ( frames != m_lastFrames ||
        ( frames && !m_checkedCueIdsForAlignment && UsesCueFrameIds( worker, *frames ) ) ) ) Align( worker, frames );

    if( traceFile.empty() && !m_livePositioned )
    {
        ImGui::SetNextWindowPos( { 300, 90 }, ImGuiCond_Always );
        ImGui::SetNextWindowSize( { 650, 180 }, ImGuiCond_Always );
        m_livePositioned = true;
    }
    if( !traceFile.empty() && !m_savedPositioned )
    {
        ImGui::SetNextWindowPos( { 300, 90 }, ImGuiCond_Always );
        ImGui::SetNextWindowSize( { 850, 420 }, ImGuiCond_Always );
        m_savedPositioned = true;
    }
    ImGui::Begin( "TracyX DX" );
    ImGui::InputText( "Session directory", m_path.data(), m_path.size() );
    ImGui::SameLine();
    if( ImGui::Button( "Load" ) )
    {
        // 記録の確認中に Pipe が同じ Session へ追記しないよう、受信を先に終了する
        StopLive();
        Load( std::filesystem::u8path( m_path.data() ) );
        if( m_loaded ) Align( worker, frames );
    }
    if( traceFile.empty() && !m_sessionDirectory.empty() )
    {
        ImGui::SameLine();
        if( ImGui::Button( "Resume live" ) )
        {
            ResetSession();
            m_status = "Reconnecting to Live Agent";
        }
    }
    if( m_loaded && m_livePid == 0 && m_anchorCount < 2 && frames && worker.GetFrameCount( *frames ) >= 2 &&
        std::chrono::steady_clock::now() - m_lastAlignment >= std::chrono::milliseconds( 500 ) )
    {
        Align( worker, frames );
        m_lastAlignment = std::chrono::steady_clock::now();
    }
    ImGui::TextUnformatted( m_status.c_str() );
    if( !m_loaded )
    {
        ImGui::End();
        DrawFrameDetails( worker, drawImage );
        return;
    }
    if( ImGui::CollapsingHeader( "Compare sessions" ) )
    {
        if( ImGui::InputText( "Before session directory", m_comparePath.data(), m_comparePath.size() ) )
        {
            m_hasComparison = false;
            m_filters = {};
        }
        ImGui::SameLine();
        const auto compare = [&] {
            tracyx::Session baseline;
            m_comparisonError.clear();
            m_hasComparison = tracyx::LoadSession( std::filesystem::u8path( m_comparePath.data() ), baseline, m_comparisonError );
            if( m_hasComparison )
                m_comparison = tracyx::CompareSessions( baseline, m_session, m_filters );
        };
        if( ImGui::Button( "Compare with current" ) ) compare();
        if( !m_comparisonError.empty() ) ImGui::TextUnformatted( m_comparisonError.c_str() );
        if( m_hasComparison )
        {
            if( m_livePid ) ImGui::TextDisabled( "Snapshot at comparison time. Compare again to refresh." );
            const auto select = []( const char* label, const std::vector<uint64_t>& ids, std::optional<uint64_t>& id ) {
                if( ids.empty() ) return false;
                bool changed = false;
                const auto preview = id ? std::to_string( *id ) :
                    ids.size() == 1 ? std::to_string( ids.front() ) + " (Auto)" : "Select one";
                if( ImGui::BeginCombo( label, preview.c_str() ) )
                {
                    if( ImGui::Selectable( "Auto (single source)", !id ) )
                    {
                        id.reset();
                        changed = true;
                    }
                    for( auto key : ids )
                    {
                        if( ImGui::Selectable( std::to_string( key ).c_str(), key == id ) )
                        {
                            id = key;
                            changed = true;
                        }
                    }
                    ImGui::EndCombo();
                }
                return changed;
            };
            bool changed = false;
            const auto metric = [&]( const char* name, const tracyx::MetricComparison& values, tracyx::MetricFilter& filter ) {
                ImGui::PushID( name );
                ImGui::SeparatorText( name );
                changed |= select( "Before ID", values.beforeIds, filter.before );
                changed |= select( "After ID", values.afterIds, filter.after );
                const auto distribution = []( const char* label, const auto& dist ) {
                    if( !dist.count ) ImGui::Text( "%s n=0 | unavailable", label );
                    else ImGui::Text( "%s n=%zu mean %.3f P50 %.3f P95 %.3f P99 %.3f ms", label, dist.count,
                        dist.meanNs / 1e6, dist.p50Ns / 1e6, dist.p95Ns / 1e6, dist.p99Ns / 1e6 );
                };
                distribution( "Before", values.before );
                distribution( "After", values.after );
                if( values.p95ChangePercent ) ImGui::Text( "P95 %+.1f%%", *values.p95ChangePercent );
                else ImGui::TextUnformatted( "P95 N/A" );
                ImGui::SameLine();
                if( values.p99ChangePercent ) ImGui::Text( "P99 %+.1f%%", *values.p99ChangePercent );
                else ImGui::TextUnformatted( "P99 N/A" );
                ImGui::PopID();
            };
            metric( "Frame interval / series", m_comparison.frame, m_filters.series );
            metric( "Displayed interval / swap chain", m_comparison.present, m_filters.swapChain );
            metric( "GPU duration per command list / queue", m_comparison.gpuWork, m_filters.queue );
            for( const auto& warning : m_comparison.warnings ) ImGui::Text( "Caution: %s", warning.c_str() );
            if( changed ) compare();
        }
    }
    const auto hover = m_frameIdByIndex.find( static_cast<size_t>( frameHover ) );
    const auto hoverFrameId = frameHover >= 0 && hover != m_frameIdByIndex.end() ? hover->second : 0;
    if( hoverFrameId != 0 ) m_lastHoverFrameId = hoverFrameId;
    if( m_sessionDirectory.empty() || m_livePid != 0 )
        ImGui::TextDisabled( "PIX attachment unavailable during live capture. Load a saved session first." );
    else if( ImGui::CollapsingHeader( "PIX Captures", ImGuiTreeNodeFlags_DefaultOpen ) )
    {
        ImGui::InputText( "Existing .wpix", m_pixPath.data(), m_pixPath.size() );
        ImGui::SameLine();
        if( ImGui::Button( "Attach" ) )
        {
            const auto file = std::filesystem::u8path( m_pixPath.data() );
            std::error_code ec;
            if( file.extension() != L".wpix" || !std::filesystem::is_regular_file( file, ec ) )
                m_status = "Select an existing .wpix file";
            else
            {
                const auto name = "pix-existing-" + std::to_string( std::chrono::steady_clock::now().time_since_epoch().count() ) + ".wpix";
                const auto localFile = m_sessionDirectory / name;
                if( !std::filesystem::copy_file( file, localFile, std::filesystem::copy_options::none, ec ) )
                {
                    m_status = "Cannot copy .wpix into the session: " + ec.message();
                }
                else
                {
                    tracyx::PixCaptureRecord capture;
                    capture.kind = tracyx::PixCaptureKind::Existing;
                    capture.fileName = name;
                    capture.completed = true;
                    std::string error;
                    if( tracyx::AppendPixCapture( m_sessionDirectory / "pix-captures.jsonl", capture, error ) )
                    {
                        m_pixCaptures.push_back( std::move( capture ) );
                        RefreshPixLinks();
                        m_status = "Existing PIX capture copied into the session";
                    }
                    else
                    {
                        std::filesystem::remove( localFile, ec );
                        m_status = error;
                    }
                }
            }
        }
        ImGui::SameLine();
        if( ImGui::Button( "Refresh PIX index" ) )
        {
            std::string error;
            if( !tracyx::LoadPixCaptures( m_sessionDirectory / "pix-captures.jsonl", m_pixCaptures, error ) )
                m_status = error;
            else { RefreshPixLinks(); m_status = "PIX capture index refreshed"; }
        }
        for( size_t index = 0; index < m_pixCaptures.size(); ++index )
        {
            const auto& capture = m_pixCaptures[index];
            const auto kind = capture.kind == tracyx::PixCaptureKind::Gpu ? "GPU" :
                capture.kind == tracyx::PixCaptureKind::Timing ? "Timing" : "Existing";
            const auto file = m_sessionDirectory / std::filesystem::u8path( capture.fileName );
            std::error_code ec;
            const auto available = capture.completed && file.extension() == L".wpix" &&
                std::filesystem::is_regular_file( std::filesystem::symlink_status( file, ec ) );
            const auto& links = m_pixLinks[index];
            const auto relatedToHover = hoverFrameId != 0 && std::any_of( links.begin(), links.end(), [&]( const auto& link ) {
                return link.seriesId == m_seriesId && link.frameId == hoverFrameId;
            } );
            ImGui::PushID( static_cast<int>( index ) );
            ImGui::Text( "%s | frame %llu | QPC %llu - %llu | %s", kind,
                static_cast<unsigned long long>( capture.frameId ),
                static_cast<unsigned long long>( capture.qpcBegin ),
                static_cast<unsigned long long>( capture.qpcEnd ), available ? "ready" : "unavailable" );
            ImGui::SameLine();
            ImGui::BeginDisabled( !available );
            if( ImGui::Button( "Open in PIX" ) ) OpenPixCapture( index );
            ImGui::EndDisabled();
            if( !links.empty() )
            {
                const auto range = std::minmax_element( links.begin(), links.end(), []( const auto& a, const auto& b ) {
                    return a.frameId < b.frameId;
                } );
                ImGui::Text( "Frame series %llu, frames %llu-%llu (%zu candidate links)%s",
                    static_cast<unsigned long long>( capture.seriesId ),
                    static_cast<unsigned long long>( ( *range.first ).frameId ),
                    static_cast<unsigned long long>( ( *range.second ).frameId ), links.size(),
                    relatedToHover ? " | hovered frame" : "" );
            }
            ImGui::TextWrapped( "%s", capture.fileName.c_str() );
            if( !capture.error.empty() ) ImGui::TextWrapped( "PIX: %s", capture.error.c_str() );
            ImGui::PopID();
        }
    }
    auto& seriesIds = m_seriesIds;
    for( ; m_seriesScanned < m_session.events.size(); ++m_seriesScanned )
    {
        const auto& event = m_session.events[m_seriesScanned];
        if( event.kind != tracyx::EventKind::FrameAnchor || event.frameLinks.empty() ) continue;
        const auto id = event.frameLinks.front().seriesId;
        const auto it = std::lower_bound( seriesIds.begin(), seriesIds.end(), id );
        if( it == seriesIds.end() || *it != id ) seriesIds.insert( it, id );
    }
    if( !seriesIds.empty() && std::find( seriesIds.begin(), seriesIds.end(), m_seriesId ) == seriesIds.end() )
    {
        m_seriesId = seriesIds.front();
        m_lastHoverFrameId = 0;
        m_diagnosticReport = {};
        Align( worker, frames );
    }
    if( seriesIds.size() > 1 && ImGui::BeginCombo( "Frame series", std::to_string( m_seriesId ).c_str() ) )
    {
        for( const auto seriesId : seriesIds )
        {
            const auto label = std::to_string( seriesId );
            if( ImGui::Selectable( label.c_str(), seriesId == m_seriesId ) )
            {
                m_seriesId = seriesId;
                m_lastHoverFrameId = 0;
                m_diagnosticReport = {};
                Align( worker, frames );
            }
        }
        ImGui::EndCombo();
    }
    ImGui::Text( "External events: %zu | aligned: %zu | unaligned: %zu | anchors: %zu",
        m_session.events.size(), m_aligned.size(), m_unaligned, m_anchorCount );
    if( const auto residual = m_session.manifest.clockResidualNs )
        ImGui::Text( "Clock fit residual: %llu ns", static_cast<unsigned long long>( *residual ) );
    else ImGui::TextUnformatted( "Clock fit residual unavailable. Alignment quality is unknown." );
    ImGui::Text( "ETW losses: %llu | Agent drops: %llu | Bridge missing: %llu",
        static_cast<unsigned long long>( m_session.manifest.lostEvents ),
        static_cast<unsigned long long>( m_session.manifest.queueDrops ),
        static_cast<unsigned long long>( m_session.manifest.bridgeMissing ) );
    ImGui::Text( "D3D12 records: %llu (decode errors %llu) | DXGK records: %llu (decode errors %llu)",
        static_cast<unsigned long long>( m_session.manifest.d3d12Events ),
        static_cast<unsigned long long>( m_session.manifest.d3d12DecodeErrors ),
        static_cast<unsigned long long>( m_session.manifest.dxgkEvents ),
        static_cast<unsigned long long>( m_session.manifest.dxgkDecodeErrors ) );
    ImGui::TextUnformatted( "ETW does not attribute session buffer losses to an individual provider." );
    ImGui::Text( "PresentMon: %s | presents: %llu | dropped: %llu",
        m_session.manifest.presentMonState == 1 ? "active" : m_session.manifest.presentMonState == 2 ? "failed" : "unavailable",
        static_cast<unsigned long long>( m_session.manifest.presentMonFrames ),
        static_cast<unsigned long long>( m_session.manifest.presentMonDropped ) );
    if( !m_session.manifest.presentMonError.empty() ) ImGui::TextUnformatted( m_session.manifest.presentMonError.c_str() );
    if( m_unaligned )
        ImGui::Text( "Unaligned: outside anchors %zu | process mismatch %zu | unconvertible clock %zu",
            m_outsideAnchors, m_processMismatch, m_unconvertibleClock );
    if( m_livePid != 0 )
    {
        ImGui::Text( "Pipe backlog: %llu | Viewer drops: %llu | Retired: %llu | Retained anchors: %zu",
            static_cast<unsigned long long>( m_liveBacklog ),
            static_cast<unsigned long long>( m_session.manifest.viewerDrops ),
            static_cast<unsigned long long>( m_window.retired ), m_window.anchors );
        ImGui::SliderInt( "Live event history", &m_historyLimit, 4096, 1000000, "%d", ImGuiSliderFlags_AlwaysClamp );
        if( m_window.retired ) ImGui::TextDisabled( "Only the retained live window is available for analysis." );
    }
    if( m_hovered > 0 && m_hovered <= m_session.events.size() )
    {
        if( ImGui::Button( "Inspect hovered event" ) ) m_selected = m_hovered;
        ImGui::SameLine();
        ImGui::Text( "Event %llu", static_cast<unsigned long long>( m_session.events[m_hovered - 1].eventId ) );
    }

    if( m_lastHoverFrameId != 0 )
    {
        if( ImGui::Button( "Analyze last hovered frame" ) )
            m_diagnosticReport = tracyx::AnalyzeFrameDiagnostics( m_session, m_seriesId, m_lastHoverFrameId );
        ImGui::SameLine();
        ImGui::Text( "Frame series %llu, frame %llu", static_cast<unsigned long long>( m_seriesId ),
            static_cast<unsigned long long>( m_lastHoverFrameId ) );
    }
    if( m_diagnosticReport.frameId != 0 )
    {
        ImGui::SeparatorText( "Frame diagnostics" );
        if( !m_diagnosticReport.hasFrameWindow )
            ImGui::TextUnformatted( "No consecutive frame anchors; no cause assessment." );
        else
        {
            ImGui::Text( "Observed frame interval: %.3f ms", ( m_diagnosticReport.endNs - m_diagnosticReport.beginNs ) / 1'000'000.0 );
            if( m_diagnosticReport.degradedQuality )
                ImGui::TextUnformatted( "Data loss, decode errors, missing anchors or clock residual reduce confidence." );
            if( m_diagnosticReport.candidates.empty() )
                ImGui::TextUnformatted( "No supported event overlaps this frame; cause unknown." );
            for( const auto& candidate : m_diagnosticReport.candidates )
            {
                ImGui::PushID( static_cast<int>( candidate.evidenceEventId ) );
                ImGui::Text( "Candidate: %s | overlap %.3f ms | uncertainty %llu ns",
                    candidate.observation.c_str(), candidate.overlapNs / 1'000'000.0,
                    static_cast<unsigned long long>( candidate.uncertaintyNs ) );
                if( ImGui::Button( "Inspect evidence" ) )
                {
                    const auto evidence = std::find_if( m_session.events.begin(), m_session.events.end(), [&]( const auto& event ) {
                        return event.eventId == candidate.evidenceEventId;
                    } );
                    if( evidence != m_session.events.end() ) m_selected = static_cast<size_t>( evidence - m_session.events.begin() ) + 1;
                }
                if( candidate.relatedEventId != 0 )
                {
                    ImGui::SameLine();
                    if( ImGui::Button( "Inspect GPU work" ) )
                    {
                        const auto evidence = std::find_if( m_session.events.begin(), m_session.events.end(), [&]( const auto& event ) {
                            return event.eventId == candidate.relatedEventId;
                        } );
                        if( evidence != m_session.events.end() ) m_selected = static_cast<size_t>( evidence - m_session.events.begin() ) + 1;
                    }
                }
                ImGui::PopID();
            }
            ImGui::TextUnformatted( "Overlap is evidence of timing, not proof of the frame's delay cause." );
        }
    }

    if( viewEnd > viewBegin && !m_aligned.empty() )
    {
        const auto width = std::max( 1.0f, ImGui::GetContentRegionAvail().x );
        constexpr float rowHeight = 22.0f;
        const auto first = m_aligned.begin() +
            ( std::lower_bound( m_prefixEnd.begin(), m_prefixEnd.end(), viewBegin ) - m_prefixEnd.begin() );
        using Lane = std::tuple<uint8_t, uint64_t, uint64_t>;
        const auto laneOf = []( const tracyx::Event& event ) -> Lane {
            if( event.source == tracyx::Source::PresentMon ) return { 1, event.swapChainId, 0 };
            if( event.kind == tracyx::EventKind::StorageRead || event.kind == tracyx::EventKind::StorageSubmit )
                return { 2, event.queueId, 0 };
            if( event.kind == tracyx::EventKind::ResourceCreate || event.kind == tracyx::EventKind::ResourceDestroy )
                return { 3, event.resourceId, 0 };
            return { 0, event.queueId, 0 };
        };
        std::set<Lane> distinctLanes;
        for( auto it = first; it != m_aligned.end() && it->begin < viewEnd; ++it )
        {
            if( it->end < viewBegin ) continue;
            const auto& event = m_session.events[it->index];
            const Lane lane = laneOf( event );
            distinctLanes.insert( lane );
        }
        if( m_selected > 0 && m_selected <= m_session.events.size() )
        {
            const auto& selected = m_session.events[m_selected - 1];
            if( std::get<0>( laneOf( selected ) ) == 0 && selected.commandListId != 0 )
                distinctLanes.insert( { 0, selected.queueId, selected.commandListId } );
        }
        ImGui::SliderInt( "Lanes per page", &m_laneLimit, 1, 128, "%d", ImGuiSliderFlags_AlwaysClamp );
        ImGui::SliderInt( "Visible event budget", &m_eventLimit, 100, 100000, "%d", ImGuiSliderFlags_AlwaysClamp );
        const int lastPage = distinctLanes.empty() ? 0 : static_cast<int>( ( distinctLanes.size() - 1 ) / m_laneLimit );
        m_lanePage = std::clamp( m_lanePage, 0, lastPage );
        if( lastPage )
        {
            ImGui::SliderInt( "Lane page (zero-based)", &m_lanePage, 0, lastPage, "%d", ImGuiSliderFlags_AlwaysClamp );
            ImGui::Text( "%zu total lanes | page %d of %d", distinctLanes.size(), m_lanePage + 1, lastPage + 1 );
        }
        std::vector<Lane> lanes;
        auto entry = std::next( distinctLanes.begin(), m_lanePage * m_laneLimit );
        while( entry != distinctLanes.end() && lanes.size() < static_cast<size_t>( m_laneLimit ) )
            lanes.push_back( *entry++ );
        const auto origin = ImGui::GetCursorScreenPos();
        const auto height = rowHeight * std::max<size_t>( 1, lanes.size() );
        ImGui::InvisibleButton( "DX lanes", { width, height } );
        const auto laneClicked = ImGui::IsItemClicked( ImGuiMouseButton_Left );
        auto* draw = ImGui::GetWindowDrawList();
        const auto span = static_cast<double>( viewEnd - viewBegin );
        for( size_t row = 0; row < lanes.size(); ++row )
        {
            const auto top = origin.y + row * rowHeight;
            const auto [laneType, laneId, detailId] = lanes[row];
            const auto label = laneType == 1 ? "Present swap chain " + std::to_string( laneId )
                : laneType == 2 ? "DirectStorage queue " + std::to_string( laneId )
                : laneType == 3 ? "D3D12 resource " + std::to_string( laneId )
                : detailId == 0 ? "DX queue " + std::to_string( laneId )
                : "DX queue " + std::to_string( laneId ) + " / command list " + std::to_string( detailId );
            draw->AddText( { origin.x + 3, top + 2 }, IM_COL32( 220, 220, 220, 255 ),
                label.c_str() );
            draw->AddLine( { origin.x, top + rowHeight - 1 }, { origin.x + width, top + rowHeight - 1 }, IM_COL32( 80, 80, 80, 255 ) );
        }
        size_t visible = 0;
        for( auto it = first; it != m_aligned.end() && it->begin < viewEnd; ++it )
        {
            if( it->end < viewBegin ) continue;
            const auto& event = m_session.events[it->index];
            const Lane lane = laneOf( event );
            const auto rowIt = std::lower_bound( lanes.begin(), lanes.end(), lane );
            const bool inRow = rowIt != lanes.end() && *rowIt == lane;
            auto detail = lanes.end();
            if( event.source != tracyx::Source::PresentMon && event.commandListId != 0 )
            {
                const Lane detailLane{ 0, event.queueId, event.commandListId };
                detail = std::lower_bound( lanes.begin(), lanes.end(), detailLane );
                if( detail != lanes.end() && *detail != detailLane ) detail = lanes.end();
            }
            if( !inRow && detail == lanes.end() ) continue;
            if( ++visible > static_cast<size_t>( m_eventLimit ) ) continue;
            const auto left = origin.x + static_cast<float>( std::clamp( ( it->begin - viewBegin ) / span, 0.0, 1.0 ) * width );
            const auto right = origin.x + std::max( 2.0f, static_cast<float>( std::clamp( ( it->end - viewBegin ) / span, 0.0, 1.0 ) * width ) );
            const auto color = event.source == tracyx::Source::PresentMon
                ? event.displayStatus == tracyx::DisplayStatus::Dropped ? IM_COL32( 225, 90, 90, 230 )
                    : event.displayStatus == tracyx::DisplayStatus::Displayed ? IM_COL32( 90, 205, 135, 230 )
                    : IM_COL32( 150, 150, 150, 230 )
                : event.kind == tracyx::EventKind::PsoCompile ? IM_COL32( 230, 175, 70, 230 ) : IM_COL32( 85, 175, 235, 230 );
            const auto drawInRow = [&]( size_t row ) {
                const auto top = origin.y + row * rowHeight + 3;
                draw->AddRectFilled( { left, top }, { std::max( left + 2, right ), top + rowHeight - 6 }, color );
                if( hoverFrameId && std::any_of( it->frameLinks.begin(), it->frameLinks.end(), [&]( const auto& link ) {
                    return link.seriesId == m_seriesId && link.frameId == hoverFrameId;
                } ) )
                    draw->AddRect( { left, top }, { std::max( left + 2, right ), top + rowHeight - 6 },
                        IM_COL32( 255, 255, 255, 255 ), 0, 0, 2.0f );
                if( ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect( { left, top }, { std::max( left + 2, right ), top + rowHeight - 6 } ) )
                {
                    m_hovered = it->index + 1;
                    ImGui::SetTooltip( "%s | %s | event %llu | swap chain %llu | command list %llu", KindName( event.kind ),
                        event.label.c_str(), static_cast<unsigned long long>( event.eventId ),
                        static_cast<unsigned long long>( event.swapChainId ),
                        static_cast<unsigned long long>( event.commandListId ) );
                    if( laneClicked )
                    {
                        m_selected = it->index + 1;
                        if( ImGui::IsMouseDoubleClicked( ImGuiMouseButton_Left ) )
                            zoom( it->begin - 1'000'000, std::max( it->end + 1'000'000, it->begin + 2'000'000 ) );
                    }
                }
            };
            if( inRow ) drawInRow( static_cast<size_t>( rowIt - lanes.begin() ) );
            if( detail != lanes.end() ) drawInRow( static_cast<size_t>( detail - lanes.begin() ) );
        }
        if( visible > static_cast<size_t>( m_eventLimit ) )
            ImGui::Text( "Visible events: %zu | omitted: %zu. Zoom in or increase the budget.",
                visible, visible - m_eventLimit );
    }

    if( m_selected > 0 && m_selected <= m_session.events.size() )
    {
        if( !m_inspectorExpanded )
        {
            ImGui::SetWindowSize( { 750, 360 } );
            m_inspectorExpanded = true;
        }
        const auto& event = m_session.events[m_selected - 1];
        ImGui::SeparatorText( "Event Inspector" );
        ImGui::Text( "%s: %s", KindName( event.kind ), event.label.c_str() );
        ImGui::Text( "Event %llu | PID %u | TID %u | source %s | clock %s",
            static_cast<unsigned long long>( event.eventId ), event.process.processId, event.threadId,
            SourceName( event.source ), ClockName( event.clock ) );
        ImGui::Text( "Raw time %llu - %llu | uncertainty %llu ns",
            static_cast<unsigned long long>( event.rawTimestamp ),
            static_cast<unsigned long long>( event.rawEndTimestamp.value_or( event.rawTimestamp ) ),
            static_cast<unsigned long long>( event.uncertaintyNs ) );
        ImGui::Text( "Device %llu | queue %llu | command list %llu | resource %llu",
            static_cast<unsigned long long>( event.deviceId ), static_cast<unsigned long long>( event.queueId ),
            static_cast<unsigned long long>( event.commandListId ), static_cast<unsigned long long>( event.resourceId ) );
        if( event.source == tracyx::Source::PresentMon )
        {
            ImGui::Text( "Swap chain %llu | display %s", static_cast<unsigned long long>( event.swapChainId ),
                event.displayStatus == tracyx::DisplayStatus::Dropped ? "dropped" :
                event.displayStatus == tracyx::DisplayStatus::Displayed ? "displayed" : "unknown" );
            const auto metric = []( const char* name, const std::optional<uint64_t>& value ) {
                if( value ) ImGui::Text( "%s: %.3f ms", name, *value / 1'000'000.0 );
                else ImGui::Text( "%s: unavailable", name );
            };
            metric( "Display interval", event.displayIntervalNs );
            metric( "GPU busy", event.gpuBusyNs );
            metric( "Display latency", event.displayLatencyNs );
            if( event.rawEndTimestamp ) ImGui::TextUnformatted( "Present to display span is shown in the lane." );
        }
        const auto found = std::find_if( m_aligned.begin(), m_aligned.end(), [&]( const auto& item ) { return item.index == m_selected - 1; } );
        if( found != m_aligned.end() )
        {
            ImGui::Text( "Tracy time %lld - %lld ns | anchor bracket uncertainty %llu ns",
                static_cast<long long>( found->begin ), static_cast<long long>( found->end ),
                static_cast<unsigned long long>( found->uncertainty ) );
            for( const auto& link : found->frameLinks )
            {
                ImGui::Text( "Frame series %llu, frame %llu (%s)",
                    static_cast<unsigned long long>( link.seriesId ), static_cast<unsigned long long>( link.frameId ),
                    link.strength == tracyx::LinkStrength::Explicit ? "explicit" : "time overlap" );
            }
            if( ImGui::Button( "Zoom to event" ) )
                zoom( found->begin - 1'000'000, std::max( found->end + 1'000'000, found->begin + 2'000'000 ) );
        }
        else ImGui::TextUnformatted( "No matching Tracy time in the current anchor range." );
        if( event.source == tracyx::Source::PresentMon )
        {
            ImGui::SeparatorText( "Related PIX captures" );
            bool anyCapture = false;
            for( size_t index = 0; index < m_pixCaptures.size(); ++index )
            {
                const auto& capture = m_pixCaptures[index];
                if( !capture.completed || capture.kind == tracyx::PixCaptureKind::Existing ) continue;
                const auto qpcOverlap = capture.qpcBegin != 0 &&
                    event.rawTimestamp >= capture.qpcBegin && event.rawTimestamp <= capture.qpcEnd;
                const auto frameOverlap = found != m_aligned.end() &&
                    std::any_of( found->frameLinks.begin(), found->frameLinks.end(), [&]( const auto& link ) {
                        return std::any_of( m_pixLinks[index].begin(), m_pixLinks[index].end(), [&]( const auto& pixLink ) {
                            return link.seriesId == pixLink.seriesId && link.frameId == pixLink.frameId;
                        } );
                    } );
                if( !qpcOverlap && !frameOverlap ) continue;
                anyCapture = true;
                ImGui::PushID( static_cast<int>( index ) );
                ImGui::Text( "%s | %s candidate | frame %llu", capture.fileName.c_str(),
                    qpcOverlap ? "QPC overlap" : "Frame overlap",
                    static_cast<unsigned long long>( capture.frameId ) );
                ImGui::SameLine();
                if( ImGui::Button( "Open related PIX" ) ) OpenPixCapture( index );
                ImGui::PopID();
            }
            if( !anyCapture ) ImGui::TextUnformatted( "No capture overlaps this Present." );
        }
    }
    ImGui::End();
    DrawFrameDetails( worker, drawImage );
}

} // namespace tracy::tracyx_viewer
