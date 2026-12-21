#pragma once

#include "tracyx/Event.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace tracyx
{

inline constexpr uint32_t LiveMagic = 0x58594354; // TCYX
inline constexpr uint32_t LiveVersion = 4;
inline constexpr size_t LiveBatchCapacity = 128;

struct WireEvent
{
    uint64_t eventId = 0;
    uint64_t rawTimestamp = 0;
    uint64_t rawEndTimestamp = 0;
    uint64_t normalizedNs = 0;
    uint64_t normalizedEndNs = 0;
    uint64_t uncertaintyNs = 0;
    uint64_t processStart100ns = 0;
    uint64_t deviceId = 0;
    uint64_t queueId = 0;
    uint64_t commandListId = 0;
    uint64_t resourceId = 0;
    uint64_t swapChainId = 0;
    uint64_t displayIntervalNs = 0;
    uint64_t gpuBusyNs = 0;
    uint64_t displayLatencyNs = 0;
    uint64_t frameId = 0;
    uint64_t frameSeriesId = 0;
    uint32_t processId = 0;
    uint32_t threadId = 0;
    uint8_t source = 0;
    uint8_t kind = 0;
    uint8_t clock = 0;
    uint8_t flags = 0;
    uint8_t displayStatus = 0;
    char label[96]{};
};

struct WireBatch
{
    uint32_t magic = LiveMagic;
    uint32_t version = LiveVersion;
    uint32_t count = 0;
    uint32_t reserved = 0;
    uint64_t qpcFrequency = 0;
    uint64_t qpcOrigin = 0;
    uint64_t processStart100ns = 0;
    uint64_t lostEvents = 0;
    uint64_t queueDrops = 0;
    uint64_t bridgeMissing = 0;
    uint64_t d3d12Events = 0;
    uint64_t dxgkEvents = 0;
    uint64_t d3d12DecodeErrors = 0;
    uint64_t dxgkDecodeErrors = 0;
    uint64_t presentMonFrames = 0;
    uint64_t presentMonDropped = 0;
    uint64_t backlog = 0;
    uint32_t processId = 0;
    uint32_t presentMonState = 0;
    char presentMonError[96]{};
    WireEvent events[LiveBatchCapacity]{};
};

static_assert( std::is_standard_layout_v<WireBatch> );

inline bool ValidWireBatch( const WireBatch& batch, uint32_t expectedPid )
{
    if( batch.magic != LiveMagic || batch.version != LiveVersion ||
        batch.count > LiveBatchCapacity || batch.processId != expectedPid ||
        batch.processStart100ns == 0 || batch.qpcFrequency == 0 || batch.presentMonState > 2 ||
        std::memchr( batch.presentMonError, '\0', sizeof( batch.presentMonError ) ) == nullptr ) return false;
    uint64_t previousId = 0;
    for( uint32_t index = 0; index < batch.count; ++index )
    {
        const auto& event = batch.events[index];
        if( event.eventId == 0 || event.eventId <= previousId ||
            event.processId != batch.processId || event.processStart100ns != batch.processStart100ns ||
            event.source > static_cast<uint8_t>( Source::Pix ) ||
            event.kind > static_cast<uint8_t>( EventKind::ResourceDestroy ) ||
            event.clock > static_cast<uint8_t>( ClockDomain::PresentMon ) ||
            event.displayStatus > static_cast<uint8_t>( DisplayStatus::Dropped ) ||
            ( event.flags & 24 ) == 24 ||
            std::memchr( event.label, '\0', sizeof( event.label ) ) == nullptr ) return false;
        previousId = event.eventId;
    }
    return true;
}

inline WireEvent ToWire( const Event& event )
{
    WireEvent wire;
    wire.eventId = event.eventId;
    wire.rawTimestamp = event.rawTimestamp;
    wire.rawEndTimestamp = event.rawEndTimestamp.value_or( 0 );
    wire.normalizedNs = event.normalizedNs.value_or( 0 );
    wire.normalizedEndNs = event.normalizedEndNs.value_or( 0 );
    wire.uncertaintyNs = event.uncertaintyNs;
    wire.processId = event.process.processId;
    wire.processStart100ns = event.process.startTime100ns;
    wire.threadId = event.threadId;
    wire.deviceId = event.deviceId;
    wire.queueId = event.queueId;
    wire.commandListId = event.commandListId;
    wire.resourceId = event.resourceId;
    wire.swapChainId = event.swapChainId;
    wire.displayIntervalNs = event.displayIntervalNs.value_or( 0 );
    wire.gpuBusyNs = event.gpuBusyNs.value_or( 0 );
    wire.displayLatencyNs = event.displayLatencyNs.value_or( 0 );
    wire.displayStatus = static_cast<uint8_t>( event.displayStatus );
    wire.source = static_cast<uint8_t>( event.source );
    wire.kind = static_cast<uint8_t>( event.kind );
    wire.clock = static_cast<uint8_t>( event.clock );
    wire.flags = static_cast<uint8_t>( ( event.rawEndTimestamp ? 1 : 0 ) |
        ( event.normalizedNs ? 2 : 0 ) | ( event.normalizedEndNs ? 4 : 0 ) |
        ( event.displayIntervalNs ? 32 : 0 ) | ( event.gpuBusyNs ? 64 : 0 ) |
        ( event.displayLatencyNs ? 128 : 0 ) );
    if( !event.frameLinks.empty() )
    {
        wire.frameId = event.frameLinks.front().frameId;
        wire.frameSeriesId = event.frameLinks.front().seriesId;
        wire.flags |= event.frameLinks.front().strength == LinkStrength::Explicit ? 8 : 16;
    }
    std::memcpy( wire.label, event.label.data(), std::min( event.label.size(), sizeof( wire.label ) - 1 ) );
    return wire;
}

inline Event FromWire( const WireEvent& wire )
{
    Event event;
    event.eventId = wire.eventId;
    event.rawTimestamp = wire.rawTimestamp;
    if( wire.flags & 1 ) event.rawEndTimestamp = wire.rawEndTimestamp;
    if( wire.flags & 2 ) event.normalizedNs = wire.normalizedNs;
    if( wire.flags & 4 ) event.normalizedEndNs = wire.normalizedEndNs;
    event.uncertaintyNs = wire.uncertaintyNs;
    event.process = { wire.processId, wire.processStart100ns };
    event.threadId = wire.threadId;
    event.deviceId = wire.deviceId;
    event.queueId = wire.queueId;
    event.commandListId = wire.commandListId;
    event.resourceId = wire.resourceId;
    event.swapChainId = wire.swapChainId;
    event.displayStatus = static_cast<DisplayStatus>( wire.displayStatus );
    if( wire.flags & 32 ) event.displayIntervalNs = wire.displayIntervalNs;
    if( wire.flags & 64 ) event.gpuBusyNs = wire.gpuBusyNs;
    if( wire.flags & 128 ) event.displayLatencyNs = wire.displayLatencyNs;
    event.source = static_cast<Source>( wire.source );
    event.kind = static_cast<EventKind>( wire.kind );
    event.clock = static_cast<ClockDomain>( wire.clock );
    if( wire.frameId ) event.frameLinks.push_back( { wire.frameId,
        ( wire.flags & 8 ) ? LinkStrength::Explicit : LinkStrength::TimeOverlap, wire.frameSeriesId } );
    size_t labelLength = 0;
    while( labelLength < sizeof( wire.label ) && wire.label[labelLength] != '\0' ) ++labelLength;
    event.label.assign( wire.label, labelLength );
    return event;
}

/// @brief Agent 起動時の QPC を世代として利用。同一 Agent の再接続では Event ID を引き継ぐ
struct LiveGeneration
{
    ProcessIdentity process;
    uint64_t origin = 0;
    bool operator==( const LiveGeneration& ) const = default;

    static LiveGeneration Of( const WireBatch& batch )
    {
        return { { batch.processId, batch.processStart100ns }, batch.qpcOrigin };
    }
};

/// @brief 外部記録の保存量とは独立に、Viewer が保持する末尾区間を管理する
struct LiveWindow
{
    uint64_t lastEvent = 0;
    uint64_t retired = 0;
    size_t anchors = 0;

    void Append( std::vector<Event>& events, const WireBatch& batch )
    {
        for( uint32_t i = 0; i < batch.count; ++i )
        {
            if( batch.events[i].eventId <= lastEvent ) continue;
            events.push_back( FromWire( batch.events[i] ) );
            if( events.back().kind == EventKind::FrameAnchor ) ++anchors;
            lastEvent = events.back().eventId;
        }
    }

    // 上限を超えたときだけまとめて返却し、毎回の先頭削除を避ける
    size_t Trim( std::vector<Event>& events, size_t limit )
    {
        if( events.size() <= limit ) return 0;
        const size_t count = std::max( events.size() - limit, limit / 8 );
        const auto end = events.begin() + count;
        anchors -= static_cast<size_t>( std::count_if( events.begin(), end,
            []( const Event& event ) { return event.kind == EventKind::FrameAnchor; } ) );
        events.erase( events.begin(), end );
        retired += count;
        return count;
    }
};

} // namespace tracyx
