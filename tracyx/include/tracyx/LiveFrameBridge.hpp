#pragma once

#include "tracyx/Session.hpp"

#include <memory>

namespace tracyx
{

/// @brief 計測点を固定容量で受け取り、別 Thread から同一 PC の Agent へ送る
class LiveFrameBridge final
{
public:
    /// @brief Agent との接続を Background で開始する
    LiveFrameBridge();
    /// @brief I/O を中止し、所有する Worker を停止する
    ~LiveFrameBridge();

    LiveFrameBridge( const LiveFrameBridge& ) = delete;
    LiveFrameBridge& operator=( const LiveFrameBridge& ) = delete;

    /// @brief 1 以上の Frame ID を持つ計測点を待機せずに Queue へ置く
    /// 未接続・競合・上限超過・不正な計測点の場合は false を返す
    [[nodiscard]] bool Push( FrameAnchorRecord anchor ) noexcept;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace tracyx
