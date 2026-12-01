#include "tracyx/LiveFrameBridge.hpp"

#undef NDEBUG
#include <cassert>
#include <chrono>
#include <cstddef>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "../agent/LiveFrameReader.hpp"
#include "../src/FrameAnchorWire.hpp"

#include <sddl.h>

namespace
{

/// @brief 実行中の Agent と同じルールでログオンセッションの SID を取得する
std::wstring LogonSid()
{
    HANDLE token = nullptr;
    assert( OpenProcessToken( GetCurrentProcess(), TOKEN_QUERY, &token ) );
    const std::unique_ptr<void, decltype( &CloseHandle )> guard( token, CloseHandle );
    DWORD length = 0;
    assert( !GetTokenInformation( token, TokenLogonSid, nullptr, 0, &length ) );
    assert( length > 0 );
    const auto buffer = std::make_unique<std::byte[]>( length );
    assert( GetTokenInformation( token, TokenLogonSid, buffer.get(), length, &length ) );
    const auto groups = reinterpret_cast<const TOKEN_GROUPS*>( buffer.get() );
    assert( groups->GroupCount == 1 );
    LPWSTR text = nullptr;
    assert( ConvertSidToStringSidW( groups->Groups[0].Sid, &text ) );
    const std::unique_ptr<void, decltype( &LocalFree )> sid( text, LocalFree );
    return text;
}

/// @brief OS の Pipe が見えるまで有限時間だけ待ち、契約外のテスト入力も送れる接続を返す
HANDLE OpenPipe( tracyx::ProcessIdentity target )
{
    const auto name = tracyx::anchor_pipe::Name( target );
    for( int retry = 0; retry < 100; ++retry )
    {
        const auto pipe = CreateFileW( name.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr );
        if( pipe != INVALID_HANDLE_VALUE ) return pipe;
        const auto error = GetLastError();
        if( retry == 99 ) std::fprintf( stderr, "Test anchor pipe failed to open (Win32 %lu)\n", error );
        std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );
    }
    return INVALID_HANDLE_VALUE;
}

} // namespace

int main()
{
    SetErrorMode( SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX );
    using namespace std::chrono_literals;
    using namespace tracyx;
    const ProcessIdentity process{ GetCurrentProcessId(), anchor_pipe::StartTime( GetCurrentProcess() ) };
    assert( process.startTime100ns != 0 );
    const auto sid = LogonSid();
    LARGE_INTEGER qpc{};
    assert( QueryPerformanceCounter( &qpc ) && qpc.QuadPart > 0 );
    const auto now = static_cast<uint64_t>( qpc.QuadPart );
    const FrameAnchorRecord anchor{ 1, now - 1, now, 0 };
    std::mutex mutex;
    std::condition_variable ready;
    std::vector<FrameAnchorRecord> received;
    const auto consume = [&]( const FrameAnchorRecord& value ) {
        const std::lock_guard lock( mutex );
        received.push_back( value );
        ready.notify_one();
    };
    const auto startReader = [&]( ProcessIdentity target ) {
        return std::jthread( [&, target]( std::stop_token stop ) { ReadLiveFrameAnchors( target, sid, stop, consume ); } );
    };

    auto reader = startReader( process );
    const auto inject = [&]( ProcessIdentity target, anchor_pipe::Batch batch ) {
        const auto pipe = OpenPipe( target );
        assert( pipe != INVALID_HANDLE_VALUE );
        const std::unique_ptr<void, decltype( &CloseHandle )> guard( pipe, CloseHandle );
        DWORD bytes = 0;
        // Agent が不正な接続を WriteFile の呼出前に切断する場合もある。
        (void)WriteFile( pipe, &batch, sizeof( batch ), &bytes, nullptr );
    };
    anchor_pipe::Batch invalid;
    invalid.count = static_cast<uint16_t>( invalid.anchors.size() + 1 );
    invalid.anchors[0] = anchor;
    inject( process, invalid );
    invalid.count = 1;
    invalid.version += 1;
    inject( process, invalid );
    invalid.version = anchor_pipe::WireVersion;
    invalid.anchors[0].qpcBefore = 0;
    inject( process, invalid );

    LiveFrameBridge bridge;
    const auto send = [&]( const FrameAnchorRecord& value ) {
        for( int retry = 0; retry < 100; ++retry )
        {
            if( bridge.Push( value ) ) return;
            std::this_thread::sleep_for( 10ms );
        }
        assert( false && "Sender did not connect to its receiver" );
    };
    assert( !bridge.Push( { 0, now, now, 0 } ) );
    send( anchor );
    {
        std::unique_lock lock( mutex );
        assert( ready.wait_for( lock, 1s, [&]() { return !received.empty(); } ) );
        assert( received.size() == 1 && received.front().frameId == 1 && received.front().qpcAfter == now );
    }

    reader.request_stop();
    reader.join();
    auto wrongTarget = process;
    ++wrongTarget.startTime100ns;
    reader = startReader( wrongTarget );
    anchor_pipe::Batch valid;
    valid.count = 1;
    valid.anchors[0] = anchor;
    inject( wrongTarget, valid );
    {
        std::unique_lock lock( mutex );
        assert( !ready.wait_for( lock, 250ms, [&]() { return received.size() != 1; } ) );
    }

    reader.request_stop();
    reader.join();
    // 同じ Sender から Agent の再起動後も送れる。切断と再接続の境界では受信が一時的に欠ける。
    reader = startReader( process );
    for( uint64_t frame = 2; frame < 80; ++frame )
    {
        (void)bridge.Push( { frame, now - 1, now, 0 } );
        std::unique_lock lock( mutex );
        if( ready.wait_for( lock, 20ms, [&]() { return received.size() >= 2; } ) ) break;
    }
    {
        const std::lock_guard lock( mutex );
        assert( received.size() >= 2 && received[1].frameId >= 2 );
    }
}
