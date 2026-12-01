#pragma once

#include "tracyx/Session.hpp"

#include <array>
#include <stop_token>
#include <string>
#include <type_traits>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

namespace tracyx::anchor_pipe
{

inline constexpr uint32_t WireMagic = 0x41584654;
inline constexpr uint16_t WireVersion = 1;
inline constexpr size_t WireCapacity = 32;

// Client と Agent だけで用いる固定幅 Record。既存の Agent–Viewer の Wire Format から独立する。
struct Batch
{
    uint32_t magic = WireMagic;
    uint16_t version = WireVersion;
    uint16_t count = 0;
    std::array<FrameAnchorRecord, WireCapacity> anchors{};
};

static_assert( sizeof( FrameAnchorRecord ) == 32 && std::is_trivially_copyable_v<FrameAnchorRecord> );
static_assert( sizeof( Batch ) == 8 + 32 * WireCapacity && std::is_trivially_copyable_v<Batch> );

/// @brief PID の再利用で別実行のアンカーが混ざらない接続名を組み立てる
inline std::wstring Name( ProcessIdentity process )
{
    return L"\\\\.\\pipe\\TracyX.FrameAnchors." + std::to_wstring( process.processId ) + L"." +
        std::to_wstring( process.startTime100ns );
}

/// @brief Windows が保持する実行開始時刻を FileTime の単位で取得する
inline uint64_t StartTime( HANDLE process ) noexcept
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if( !GetProcessTimes( process, &created, &exited, &kernel, &user ) ) return 0;
    return ( static_cast<uint64_t>( created.dwHighDateTime ) << 32 ) | created.dwLowDateTime;
}

/// @brief 保留 I/O を停止時に取り消し、OS が OVERLAPPED を使い終えてから戻る
inline bool Complete( HANDLE pipe, OVERLAPPED& operation, DWORD& bytes, std::stop_token stop,
    DWORD timeout = INFINITE ) noexcept
{
    while( !stop.stop_requested() )
    {
        const DWORD waited = WaitForSingleObject( operation.hEvent, timeout == INFINITE ? 50 : timeout );
        if( waited == WAIT_OBJECT_0 ) return GetOverlappedResult( pipe, &operation, &bytes, FALSE ) != FALSE;
        if( waited != WAIT_TIMEOUT || timeout != INFINITE ) break;
    }
    CancelIoEx( pipe, &operation );
    return GetOverlappedResult( pipe, &operation, &bytes, TRUE ) != FALSE;
}

/// @brief 無効な Frame や時刻が後段の同期処理へ入るのを防ぐ
inline bool Valid( const FrameAnchorRecord& anchor ) noexcept
{
    return anchor.frameId != 0 && anchor.qpcBefore != 0 && anchor.qpcAfter >= anchor.qpcBefore;
}

} // namespace tracyx::anchor_pipe
