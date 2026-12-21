#pragma once

#include "tracyx/CueFrameTrace.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace tracy { class Worker; struct FrameData; struct MessageData; }

namespace tracy::tracyx_viewer
{
struct CpuFrameSpan
{
    int64_t begin;
    int64_t end;
};

using CpuFrameSpans = std::array<std::optional<CpuFrameSpan>, 4>;

class CueFrameDetails
{
public:
    void Update( const Worker& worker );

    [[nodiscard]] uint64_t FrameId( const Worker& worker, const FrameData& frames, int index ) const;
    [[nodiscard]] bool HasFrameIds() const { return !m_renderFrames.empty(); }

    [[nodiscard]] const CpuFrameSpans* CpuSpans( uint64_t id ) const;

    [[nodiscard]] const tracyx::CueFrameTrace& Trace( const Worker& worker );

private:
    std::unordered_map<int16_t, size_t> m_zoneSizes;
    std::unordered_map<uint64_t, CpuFrameSpans> m_cpu;
    std::map<int64_t, uint64_t> m_renderFrames;
    std::vector<const MessageData*> m_order;
    tracyx::CueFrameTrace m_trace;
};
} // namespace tracy::tracyx_viewer
