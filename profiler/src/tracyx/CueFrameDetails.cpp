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

/// @brief ライブ受信時の時刻順の途中挿入に対応し、既存 Message を二重登録しない
const tracyx::CueFrameTrace& CueFrameDetails::Trace( const Worker& worker )
{
    const auto& messages = worker.GetMessages();
    if( messages.size() == m_order.size() ) return m_trace;
    if( messages.size() < m_order.size() )
    {
        m_order.clear();
        m_trace = {};
    }
    // Worker の既存 Message は追加で後ろへ移るだけなので、等しい接頭部を二分探索できる
    size_t begin = 0;
    size_t end = m_order.size();
    while( begin < end )
    {
        const auto mid = begin + ( end - begin ) / 2;
        if( m_order[mid] == messages[mid].get() ) begin = mid + 1;
        else end = mid;
    }
    size_t previous = begin;
    for( size_t i = begin; i < messages.size(); ++i )
    {
        if( previous < m_order.size() && m_order[previous] == messages[i].get() ) ++previous;
        else m_trace.Add( worker.GetString( messages[i]->ref ) );
    }
    m_order.resize( messages.size() );
    for( size_t i = begin; i < messages.size(); ++i ) m_order[i] = messages[i].get();
    return m_trace;
}
} // namespace tracy::tracyx_viewer
