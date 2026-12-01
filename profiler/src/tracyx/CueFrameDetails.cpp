#include "CueFrameDetails.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <string_view>

#include "../../../server/TracyWorker.hpp"

namespace tracy::tracyx_viewer
{
namespace
{
constexpr std::array<std::string_view, 4> CpuZoneNames{ "Frame.Main", "Frame.Update", "Frame.Render", "DXGI.Present" };

/// @brief ZoneValue が保存する "205 [0xcd]" 形式から十進の Frame ID を取得する
uint64_t ReadFrameId( std::string_view text )
{
    uint64_t id = 0;
    const auto result = std::from_chars( text.data(), text.data() + text.size(), id );
    return result.ec == std::errc{} && std::string_view( result.ptr, text.data() + text.size() ).starts_with( " [0x" )
        ? id : 0;
}
}

void CueFrameDetails::Update( const Worker& worker )
{
    // Viewer が Worker の読み取り Lock を保持している間に、完了した CPU 区間を取り込む
    if( !worker.AreSourceLocationZonesReady() ) return;
    for( const auto& [location, record] : worker.GetSourceLocationZones() )
    {
        const auto& source = worker.GetSourceLocation( location );
        const std::string_view name = worker.GetZoneName( source );
        const auto zoneName = std::find( CpuZoneNames.begin(), CpuZoneNames.end(), name );
        if( zoneName == CpuZoneNames.end() ) continue;
        const std::string_view function = worker.GetString( source.function );
        const auto index = static_cast<size_t>( zoneName - CpuZoneNames.begin() );
        const auto expected = index == 3 ? "cue::dx12::DX12SwapChain::" : "cue::FrameController::";
        if( function.find( expected ) == std::string_view::npos ) continue;

        const auto& zones = record.zones;
        auto& count = m_zoneSizes[location];
        // 各計測点は同じ Thread で時刻順に終わる。順序が崩れた場合は ID を使って再採取する
        if( count == zones.size() ) continue;
        for( size_t i = zones.is_sorted() ? count : 0; i < zones.size(); ++i )
        {
            const auto& zone = *zones[i].Zone();
            if( !zone.IsEndValid() || !worker.HasZoneExtra( zone ) ) continue;
            const auto& extra = worker.GetZoneExtra( zone );
            if( !extra.text.Active() ) continue;
            const auto id = ReadFrameId( worker.GetString( extra.text ) );
            if( id == 0 ) continue;
            m_cpu[id][index] = CpuFrameSpan{ zone.Start(), zone.End() };
            if( index == 2 ) m_renderFrames.try_emplace( zone.Start(), id );
        }
        count = zones.size();
    }
}

uint64_t CueFrameDetails::FrameId( const Worker& worker, const FrameData& frames, int index ) const
{
    // CueEngine は Render の直前に基底 Frame を開始する
    if( &frames != worker.GetFramesBase() || index < 0 || static_cast<size_t>( index ) >= worker.GetFrameCount( frames ) ) return 0;
    const auto zone = m_renderFrames.lower_bound( worker.GetFrameBegin( frames, index ) );
    return zone != m_renderFrames.end() && zone->first < worker.GetFrameEnd( frames, index ) ? zone->second : 0;
}

const CpuFrameSpans* CueFrameDetails::CpuSpans( uint64_t id ) const
{
    const auto it = m_cpu.find( id );
    return it != m_cpu.end() ? &it->second : nullptr;
}

const std::vector<GpuPassSample>& CueFrameDetails::GpuPasses( const Worker& worker, uint64_t id )
{
    const auto& messages = worker.GetMessages();
    if( m_gpuFrame == id && m_messageCount == messages.size() ) return m_gpuPasses;
    m_gpuFrame = id;
    m_messageCount = messages.size();
    m_gpuPasses.clear();

    const auto* cpu = CpuSpans( id );
    if( !cpu || !( *cpu )[2] ) return m_gpuPasses;
    const auto first = std::lower_bound( messages.begin(), messages.end(), ( *cpu )[2]->begin,
        []( const auto& message, int64_t time ) { return message->time < time; } );
    // GPU 計測結果はフェンス回収後に届くため、Message が持つ Frame ID で取り出す
    const auto match = " frame " + std::to_string( id ) + " ";
    for( auto i = first; i != messages.end(); ++i )
    {
        const std::string_view message = worker.GetString( (*i)->ref );
        if( !message.starts_with( "GPU " ) || !message.ends_with( " ms" ) ) continue;
        const auto frame = message.rfind( " frame " );
        if( frame == std::string_view::npos || frame <= 4 || !message.substr( frame ).starts_with( match ) ) continue;
        const auto start = message.data() + frame + match.size();
        const auto end = message.data() + message.size() - 3;
        if( start >= end ) continue;
        double duration = 0;
        const auto result = std::from_chars( start, end, duration );
        if( result.ec == std::errc{} && result.ptr == end && std::isfinite( duration ) && duration >= 0 )
            m_gpuPasses.push_back( { std::string( message.substr( 4, frame - 4 ) ), duration } );
    }
    return m_gpuPasses;
}
} // namespace tracy::tracyx_viewer
