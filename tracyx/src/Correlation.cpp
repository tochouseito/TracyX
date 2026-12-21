#include "tracyx/Correlation.hpp"

#include <algorithm>
#include <limits>

namespace tracyx
{

bool FrameCorrelator::AddFrame( FrameSpan frame )
{
    if( frame.frameId == 0 || frame.beginNs > frame.endNs ) return false;
    if( !m_keys.emplace( frame.process.processId, frame.process.startTime100ns, frame.seriesId, frame.frameId ).second )
        return false;
    if( !m_frames.empty() && ( frame.beginNs < m_frames.back().beginNs || frame.endNs < m_frames.back().endNs ) )
        m_ordered = false;
    m_frames.push_back( frame );
    return true;
}

std::vector<FrameLink> FrameCorrelator::FindLinks( const Event& event ) const
{
    if( !event.frameLinks.empty() ) return event.frameLinks;
    if( !event.normalizedNs ) return {};

    const auto begin = *event.normalizedNs > event.uncertaintyNs
        ? *event.normalizedNs - event.uncertaintyNs : 0;
    const auto eventEnd = event.normalizedEndNs.value_or( *event.normalizedNs );
    const auto end = event.uncertaintyNs > std::numeric_limits<uint64_t>::max() - eventEnd
        ? std::numeric_limits<uint64_t>::max() : eventEnd + event.uncertaintyNs;

    std::vector<FrameLink> links;
    // 時刻順が保証できる場合だけ、重なり得る Frame に探索を限定する
    auto first = m_frames.begin();
    if( m_ordered )
        first = std::lower_bound( first, m_frames.end(), begin,
            []( const FrameSpan& frame, uint64_t time ) { return frame.endNs < time; } );
    for( auto it = first; it != m_frames.end(); ++it )
    {
        const auto& frame = *it;
        if( m_ordered && frame.beginNs > end ) break;
        if( frame.process == event.process && begin <= frame.endNs && end >= frame.beginNs )
        {
            links.push_back( { frame.frameId, LinkStrength::TimeOverlap, frame.seriesId } );
        }
    }
    return links;
}

} // namespace tracyx
