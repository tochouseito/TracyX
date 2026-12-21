#pragma once

#include "tracyx/Event.hpp"

#include <set>
#include <tuple>
#include <vector>

namespace tracyx
{

struct FrameSpan
{
    uint64_t frameId = 0;
    ProcessIdentity process;
    uint64_t beginNs = 0;
    uint64_t endNs = 0;
    uint64_t seriesId = 0;
};

class FrameCorrelator
{
public:
    bool AddFrame( FrameSpan frame );
    std::vector<FrameLink> FindLinks( const Event& event ) const;

private:
    std::vector<FrameSpan> m_frames;
    std::set<std::tuple<uint32_t, uint64_t, uint64_t, uint64_t>> m_keys;
    bool m_ordered = true;
};

} // namespace tracyx
