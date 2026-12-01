#include "tracyx/LiveFrameBridge.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "FrameAnchorWire.hpp"

namespace tracyx
{

struct LiveFrameBridge::State
{
    std::atomic<bool> connected{ false };
    std::mutex mutex;
    std::condition_variable ready;
    // Queue は Frame を待たせず、Worker 側も File やネットワークへアクセスしない。
    std::array<FrameAnchorRecord, anchor_pipe::WireCapacity * 8> queue;
    size_t head = 0;
    size_t count = 0;
    std::jthread worker;

    State()
    {
        const ProcessIdentity process{ GetCurrentProcessId(), anchor_pipe::StartTime( GetCurrentProcess() ) };
        if( process.startTime100ns == 0 ) return;
        const auto name = anchor_pipe::Name( process );
        worker = std::jthread( [this, name]( std::stop_token stop ) { Run( name, stop ); } );
    }

    ~State()
    {
        if( !worker.joinable() ) return;
        {
            const std::lock_guard lock( mutex );
            worker.request_stop();
        }
        ready.notify_one();
        worker.join();
    }

    /// @brief 送信容量を超えた場合に計測値を捨て、ゲームを進行させる
    bool Push( FrameAnchorRecord anchor ) noexcept
    {
        if( !connected.load( std::memory_order_relaxed ) || !anchor_pipe::Valid( anchor ) ) return false;
        {
            const std::unique_lock lock( mutex, std::try_to_lock );
            if( !lock.owns_lock() || !connected.load( std::memory_order_relaxed ) || count == queue.size() ) return false;
            queue[( head + count ) % queue.size()] = anchor;
            ++count;
        }
        ready.notify_one();
        return true;
    }

    /// @brief Agent の後起動と再接続を扱い、接続と送信の待機を Worker に閉じ込める
    void Run( const std::wstring& name, std::stop_token stop ) noexcept
    {
        const auto completed = CreateEventW( nullptr, TRUE, FALSE, nullptr );
        if( !completed ) return;
        while( !stop.stop_requested() )
        {
            const auto pipe = CreateFileW( name.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr );
            if( pipe != INVALID_HANDLE_VALUE )
            {
                connected.store( true, std::memory_order_relaxed );
                Send( pipe, completed, stop );
                CloseHandle( pipe );
            }
            std::unique_lock lock( mutex );
            // 前セッション宛ての点は新しい Agent に引き継がない。
            connected.store( false, std::memory_order_relaxed );
            count = 0;
            ready.wait_for( lock, std::chrono::milliseconds( 100 ), [&]() { return stop.stop_requested(); } );
        }
        CloseHandle( completed );
    }

    /// @brief 送信が詰まった Pipe を離れ、ゲーム終了時は保留 I/O を取り消す
    void Send( HANDLE pipe, HANDLE completed, std::stop_token stop ) noexcept
    {
        while( !stop.stop_requested() )
        {
            anchor_pipe::Batch batch;
            {
                std::unique_lock lock( mutex );
                ready.wait( lock, [&]() { return stop.stop_requested() || count != 0; } );
                if( stop.stop_requested() ) break;
                batch.count = static_cast<uint16_t>( std::min( count, batch.anchors.size() ) );
                for( size_t i = 0; i < batch.count; ++i ) batch.anchors[i] = queue[( head + i ) % queue.size()];
                head = ( head + batch.count ) % queue.size();
                count -= batch.count;
            }
            OVERLAPPED operation{};
            operation.hEvent = completed;
            ResetEvent( completed );
            DWORD bytes = 0;
            if( !WriteFile( pipe, &batch, sizeof( batch ), &bytes, &operation ) &&
                ( GetLastError() != ERROR_IO_PENDING || !anchor_pipe::Complete( pipe, operation, bytes, stop, 100 ) ) )
                break;
            if( bytes != sizeof( batch ) ) break;
        }
    }
};

LiveFrameBridge::LiveFrameBridge()
    : m_state( std::make_unique<State>() )
{
}

LiveFrameBridge::~LiveFrameBridge() = default;

bool LiveFrameBridge::Push( FrameAnchorRecord anchor ) noexcept
{
    return m_state->Push( anchor );
}

} // namespace tracyx
