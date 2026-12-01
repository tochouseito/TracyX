#pragma once

#include "tracyx/Session.hpp"

#include <functional>
#include <stop_token>
#include <string>

namespace tracyx
{

/// @brief Agent の Worker で対象の実行に一致する Frame Anchor だけを受信する
void ReadLiveFrameAnchors( ProcessIdentity target, const std::wstring& logonSid, std::stop_token stop,
    const std::function<void( const FrameAnchorRecord& )>& consume );

} // namespace tracyx
