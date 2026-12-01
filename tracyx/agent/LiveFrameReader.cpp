#include "LiveFrameReader.hpp"

#include <cstdio>
#include <memory>

#include "../src/FrameAnchorWire.hpp"

#include <sddl.h>

namespace tracyx
{
namespace
{

/// @brief 接続元を Pipe から取得し、対象 PID と開始時刻の両方を照合する
bool MatchesTarget( HANDLE pipe, ProcessIdentity target ) noexcept
{
    ULONG pid = 0;
    if( !GetNamedPipeClientProcessId( pipe, &pid ) || pid != target.processId ) return false;
    const auto process = OpenProcess( PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid );
    if( !process ) return false;
    const auto start = anchor_pipe::StartTime( process );
    CloseHandle( process );
    return start == target.startTime100ns;
}

/// @brief Pipe の Message 境界単位で検証し、切断時は次の接続へ戻る
void ReadConnection( HANDLE pipe, HANDLE completed, std::stop_token stop,
    const std::function<void( const FrameAnchorRecord& )>& consume )
{
    while( !stop.stop_requested() )
    {
        anchor_pipe::Batch batch;
        OVERLAPPED operation{};
        operation.hEvent = completed;
        ResetEvent( completed );
        DWORD bytes = 0;
        if( !ReadFile( pipe, &batch, sizeof( batch ), &bytes, &operation ) &&
            ( GetLastError() != ERROR_IO_PENDING || !anchor_pipe::Complete( pipe, operation, bytes, stop ) ) ) return;
        if( bytes != sizeof( batch ) || batch.magic != anchor_pipe::WireMagic ||
            batch.version != anchor_pipe::WireVersion || batch.count == 0 || batch.count > batch.anchors.size() ) return;
        LARGE_INTEGER now{};
        if( !QueryPerformanceCounter( &now ) || now.QuadPart <= 0 ) return;
        for( size_t i = 0; i < batch.count; ++i )
        {
            const auto& anchor = batch.anchors[i];
            if( !anchor_pipe::Valid( anchor ) || anchor.qpcAfter > static_cast<uint64_t>( now.QuadPart ) ) return;
        }
        for( size_t i = 0; i < batch.count; ++i ) consume( batch.anchors[i] );
    }
}

} // namespace

void ReadLiveFrameAnchors( ProcessIdentity target, const std::wstring& logonSid, std::stop_token stop,
    const std::function<void( const FrameAnchorRecord& )>& consume )
{
    const auto name = anchor_pipe::Name( target );
    // Agent–Viewer 接続と同じ Logon 単位の DACL を使用する。
    const auto sddl = L"D:P(A;;GA;;;" + logonSid + L")(A;;GA;;;SY)";
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if( !ConvertStringSecurityDescriptorToSecurityDescriptorW( sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr ) )
    {
        std::fwprintf( stderr, L"Cannot secure Frame Anchor pipe (Win32 %lu).\n", GetLastError() );
        return;
    }
    const std::unique_ptr<void, decltype( &LocalFree )> descriptorGuard( descriptor, LocalFree );
    SECURITY_ATTRIBUTES security{ sizeof( SECURITY_ATTRIBUTES ), descriptor, FALSE };
    const auto pipe = CreateNamedPipeW( name.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED |
        FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 0, sizeof( anchor_pipe::Batch ) * 8, 0, &security );
    if( pipe == INVALID_HANDLE_VALUE )
    {
        std::fwprintf( stderr, L"Cannot create Frame Anchor pipe (Win32 %lu).\n", GetLastError() );
        return;
    }
    const std::unique_ptr<void, decltype( &CloseHandle )> pipeGuard( pipe, CloseHandle );
    const auto completed = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    if( !completed ) return;
    const std::unique_ptr<void, decltype( &CloseHandle )> eventGuard( completed, CloseHandle );
    while( !stop.stop_requested() )
    {
        OVERLAPPED operation{};
        operation.hEvent = completed;
        ResetEvent( completed );
        bool connected = ConnectNamedPipe( pipe, &operation ) != FALSE;
        if( !connected )
        {
            const DWORD error = GetLastError();
            DWORD bytes = 0;
            connected = error == ERROR_PIPE_CONNECTED ||
                ( error == ERROR_IO_PENDING && anchor_pipe::Complete( pipe, operation, bytes, stop ) );
        }
        if( connected && MatchesTarget( pipe, target ) ) ReadConnection( pipe, completed, stop, consume );
        DisconnectNamedPipe( pipe );
    }
}

} // namespace tracyx
