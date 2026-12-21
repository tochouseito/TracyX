#pragma once

#include "CueFrameDetails.hpp"
#include "tracyx/Session.hpp"
#include "tracyx/Diagnostics.hpp"
#include "tracyx/Comparison.hpp"
#include "tracyx/LiveProtocol.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace tracy { class Worker; struct FrameData; struct FrameImage; }

namespace tracy::tracyx_viewer
{

class Panel
{
public:
    ~Panel();
    void PrepareFrames( const Worker& worker );
    [[nodiscard]] uint64_t DisplayFrameId( const Worker& worker, const FrameData& frames, int index ) const;
    [[nodiscard]] bool UsesCueFrameIds( const Worker& worker, const FrameData& frames ) const;
    [[nodiscard]] int FindFrameIndex( const Worker& worker, const FrameData& frames, uint64_t id ) const;
    void SelectFrame( const FrameData& frames, int index );
    void Draw( const std::string& traceFile, Worker& worker, const FrameData* frames,
        int64_t viewBegin, int64_t viewEnd, int frameHover,
        const std::function<void( int64_t, int64_t )>& zoom,
        const std::function<void( const FrameImage& )>& drawImage );

private:
    struct AlignedEvent
    {
        size_t index = 0;
        int64_t begin = 0;
        int64_t end = 0;
        uint64_t uncertainty = 0;
        std::vector<tracyx::FrameLink> frameLinks;
    };

    struct AlignedAnchor
    {
        uint64_t eventId;
        uint64_t series;
        int64_t begin;
        int64_t end;
        bool operator==( const AlignedAnchor& ) const = default;
    };

    void Load( const std::filesystem::path& directory );
    void Align( Worker& worker, const FrameData* frames );
    [[nodiscard]] std::vector<std::pair<size_t, const tracyx::Event*>> MatchFrameIntervals( const Worker& worker,
        const FrameData& frames, const std::vector<const tracyx::Event*>& anchors, size_t maxMatchCount ) const;
    void StopLive();
    void ResetSession();
    void ResetAlignment();
    void StartLive( uint32_t pid );
    void PollLive( Worker& worker, const FrameData* frames );
    void RefreshPixLinks();
    void OpenPixCapture( size_t index );
    void DrawFrameDetails( const Worker& worker, const std::function<void( const FrameImage& )>& drawImage );

    tracyx::Session m_session;
    CueFrameDetails m_cueFrames;
    const FrameData* m_selectedFrames = nullptr;
    int m_selectedFrame = -1;
    uint64_t m_baselineFrame = 0;
    bool m_focusFrameDetails = false;
    std::vector<AlignedEvent> m_aligned;
    std::vector<AlignedAnchor> m_alignmentAnchors;
    std::vector<int64_t> m_prefixEnd;
    std::unordered_map<size_t, uint64_t> m_frameIdByIndex;
    std::vector<uint64_t> m_seriesIds;
    size_t m_seriesScanned = 0;
    const FrameData* m_lastFrames = nullptr;
    std::array<char, 1024> m_path{};
    std::array<char, 1024> m_pixPath{};
    std::array<char, 1024> m_comparePath{};
    std::filesystem::path m_sessionDirectory;
    std::vector<tracyx::PixCaptureRecord> m_pixCaptures;
    std::vector<std::vector<tracyx::FrameLink>> m_pixLinks;
    tracyx::FrameDiagnosticReport m_diagnosticReport;
    tracyx::SessionComparison m_comparison;
    tracyx::ComparisonFilters m_filters;
    int m_laneLimit = 48;
    int m_lanePage = 0;
    int m_eventLimit = 20000;
    int m_historyLimit = 100000;
    bool m_hasComparison = false;
    std::string m_comparisonError;
    uint64_t m_lastHoverFrameId = 0;
    std::string m_traceFile;
    std::string m_status;
    size_t m_selected = 0;
    size_t m_hovered = 0;
    bool m_inspectorExpanded = false;
    std::optional<uint64_t> m_savedResidual;
    uint64_t m_seriesId = 0;
    size_t m_anchorCount = 0;
    size_t m_unaligned = 0;
    size_t m_processMismatch = 0;
    size_t m_unconvertibleClock = 0;
    size_t m_outsideAnchors = 0;
    bool m_loaded = false;
    bool m_checkedCueIdsForAlignment = false;
    bool m_autoLoadChecked = false;
    bool m_livePositioned = false;
    bool m_savedPositioned = false;
    uint32_t m_livePid = 0;
    tracyx::LiveWindow m_window;
    tracyx::LiveGeneration m_liveGeneration;
    tracyx::LiveGeneration m_receivingGeneration;
    uint64_t m_liveBacklog = 0;
    uint64_t m_viewerDrops = 0; // m_liveMutex
    uint64_t m_lastAlignedId = 0;
    std::chrono::steady_clock::time_point m_lastAlignment{};
    std::atomic<bool> m_liveRunning{ false };
    std::atomic<bool> m_liveDisconnected{ false };
    std::thread m_liveThread;
    std::mutex m_liveMutex;
    std::string m_liveError;
    std::deque<tracyx::WireBatch> m_liveQueue;
};

} // namespace tracy::tracyx_viewer
